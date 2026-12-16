/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-web-sessions.h"

G_BEGIN_DECLS
#define GCAL_TYPE_CONFERENCE_WEB_FLOW (gcal_conference_web_flow_get_type ())
G_DECLARE_FINAL_TYPE (GcalConferenceWebFlow, gcal_conference_web_flow, GCAL, CONFERENCE_WEB_FLOW, GObject)
GcalConferenceWebFlow *gcal_conference_web_flow_new (GcalConferenceWebSessions *);
/* Only compiled provider adapters may supply URI/script. The function body is
 * evaluated once in the top frame, in an isolated JavaScript world, after the
 * exact target URI finishes loading. It must return bounded JSON text containing
 * only the adapter's whitelisted public result fields. The adapter independently
 * verifies authenticated identity and remote ownership before mutation.
 *
 * Interactive mode is for sign-in only; no mutation. It waits for the user to
 * finish SSO and press Continue before invoking the script. The timeout starts
 * after Continue; provider sign-in/MFA itself is not cut short by that timer.
 * A mutation runs hidden and
 * never opens sign-in implicitly. Cancellation/failure after invoking its script
 * is UNKNOWN_OUTCOME, never permission to resubmit. HTTP numeric loopback is
 * accepted for private integration servers; real providers must use HTTPS. */
void gcal_conference_web_flow_run_async (GcalConferenceWebFlow *, const char *uuid, const char *uri, const char *script, gboolean interactive, gboolean mutating, GtkWindow *nullable_parent, guint timeout_seconds, GCancellable *, GAsyncReadyCallback, gpointer);
/* Opt-in for a compiled provider's first-party page API, e.g. its own scheduler.
 * Runs only in the top-frame page world at the exact URI under the same lease.
 * An interactive flow may probe once the exact target's DOM is ready, before
 * WEBKIT_LOAD_FINISHED, and retries an early error while that document is still
 * loading; a result is accepted only while the exact URI is current.
 * Page code is trusted as that provider. Never accept scripts from event/user
 * text; validate returned identity/resource fields. Default callers stay in the
 * isolated world. Use run_finish for either entry point. */
void gcal_conference_web_flow_run_page_async (GcalConferenceWebFlow *, const char *uuid, const char *uri, const char *script, gboolean interactive, gboolean mutating, GtkWindow *nullable_parent, guint timeout_seconds, GCancellable *, GAsyncReadyCallback, gpointer);
char *gcal_conference_web_flow_run_finish (GcalConferenceWebFlow *, GAsyncResult *, GError **);
G_END_DECLS
