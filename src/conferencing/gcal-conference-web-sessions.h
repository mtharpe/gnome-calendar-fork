/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-types.h"
#include <webkit/webkit.h>

G_BEGIN_DECLS
#define GCAL_TYPE_CONFERENCE_WEB_SESSIONS (gcal_conference_web_sessions_get_type ())
G_DECLARE_FINAL_TYPE (GcalConferenceWebSessions, gcal_conference_web_sessions, GCAL, CONFERENCE_WEB_SESSIONS, GObject)
/* Main-thread only. Root is a private, application-owned directory, never an
 * ordinary browser profile. Instances for the same canonical root are shared. */
GcalConferenceWebSessions *gcal_conference_web_sessions_new (GFile *root, GError **error);
/* A lease serializes sign-in, mutation and disconnect for one connection.
 * Caller owns the returned reference and must release the lease separately. */
WebKitNetworkSession *gcal_conference_web_sessions_acquire (GcalConferenceWebSessions *, const char *uuid, GError **);
void gcal_conference_web_sessions_release (GcalConferenceWebSessions *, const char *uuid);
void gcal_conference_web_sessions_clear_async (GcalConferenceWebSessions *, const char *uuid, GCancellable *, GAsyncReadyCallback, gpointer);
gboolean gcal_conference_web_sessions_clear_finish (GcalConferenceWebSessions *, GAsyncResult *, GError **);
G_END_DECLS
