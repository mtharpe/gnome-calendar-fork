/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-http.h"
G_BEGIN_DECLS
#define GCAL_TYPE_CONFERENCE_WORKSTATION (gcal_conference_workstation_get_type ())
G_DECLARE_FINAL_TYPE (GcalConferenceWorkstation, gcal_conference_workstation, GCAL, CONFERENCE_WORKSTATION, GObject)
/* The optional bus is an isolated fixture/development session. Production uses
 * the current workstation bus, never imports cookies or copies GOA secrets. */
GcalConferenceWorkstation *gcal_conference_workstation_new (GcalConferenceHttp *, GDBusConnection *nullable_bus);
void gcal_conference_workstation_connect_async (GcalConferenceWorkstation *, const char *provider, const char *account_key, const char *uuid, GcalConferenceConnection *nullable_existing, GCancellable *, GAsyncReadyCallback, gpointer);
GcalConferenceConnection *gcal_conference_workstation_connect_finish (GcalConferenceWorkstation *, GAsyncResult *, GError **);
/* Re-fetch the exact GOA account's token and re-verify immutable identity before
 * each request. No registration, extra scope, cookie import or automatic retry. */
void gcal_conference_workstation_send_async (GcalConferenceWorkstation *, GcalConferenceConnection *, const char *account_key, GcalConferenceHttpRequest *, GCancellable *, GAsyncReadyCallback, gpointer);
GcalConferenceHttpResponse *gcal_conference_workstation_send_finish (GcalConferenceWorkstation *, GAsyncResult *, GError **);
G_END_DECLS
