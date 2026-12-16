/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-provider.h"
#include "gcal-conference-web-sessions.h"
G_BEGIN_DECLS
/* #71: Zoom's scheduling page loads its module as this prefix, an 8-character
 * content hash and ".js". Each deploy changes the hash, so the page script finds
 * the module on the page rather than by a pinned name. */
#define GCAL_ZOOM_WEB_SCHEDULER_MODULE_PREFIX "https://st1.zoom.us/fe-static/web-schedule-V3/js/app."
/* Reviewed fingerprints (zoom-web-protocol.js normalizeSource, SHA-256 hex,
 * comma-separated) of the page's own POST wrapper for saves. Calendar calls only
 * the export whose source has one of them. A changed wrapper is refused (10)
 * before any request: review it as docs/development/zoom-refusal-diagnostics.md
 * describes. */
#define GCAL_ZOOM_WEB_SCHEDULER_WRAPPERS "187e0ae1fa65195bbbab9328f278d14ed7c9ddc4c01874dfade9506b94123385"
GcalConferenceProvider *gcal_conference_zoom_web_new (GcalConferenceWebSessions *sessions);
GcalConferenceProvider *gcal_conference_zoom_web_new_full (GcalConferenceWebSessions *sessions, gboolean hosting_verified);
/* Numeric HTTP loopback only, for private protocol fixtures. */
GcalConferenceProvider *gcal_conference_zoom_web_new_for_origin (GcalConferenceWebSessions *sessions, const char *origin, GError **error);
GcalConferenceProvider *gcal_conference_zoom_web_new_for_origin_full (GcalConferenceWebSessions *sessions, const char *origin, gboolean hosting_verified, GError **error);

/* The adapter's pure steps, which need no web page: tests call them directly.
 * Each sets *refusal to the check behind an UNSUPPORTED (or, for a reply,
 * INELIGIBLE) error, and to NONE otherwise (#59). */
/* The identity the profile script returned, as a connection for @uuid; with
 * @nullable_existing, only the same host and organization. */
GcalConferenceConnection *gcal_conference_zoom_web_read_identity (const char *uuid, GcalConferenceConnection *nullable_existing,
                                                                 const char *json, GcalConferenceRefusal *refusal, GError **error);
/* The request as Zoom's form takes it: ISO date, 24-hour time, time zone
 * identifier (UTC for an ambiguous wall time) and whole minutes. */
gboolean gcal_conference_zoom_web_wire_request (const GcalConferenceRequest *request, char **wire_date, char **wire_time,
                                                char **wire_timezone, gint64 *wire_minutes, GcalConferenceRefusal *refusal,
                                                GError **error);
/* The page script that runs an operation: @protocol as-is, then the operation
 * reading its arguments through JSON.parse of @parameters_json. The arguments
 * are escaped here so hostile meeting text cannot leave the string literal. */
char *gcal_conference_zoom_web_build_script (const char *protocol, gsize protocol_len, const char *operation, gsize operation_len, const char *parameters_json);
/* The error a page script reply carrying "error" fails with, or NULL for any
 * other reply. Its message never includes text from the reply. */
GError *gcal_conference_zoom_web_reply_error (const char *json, GcalConferenceRefusal *refusal);
G_END_DECLS
