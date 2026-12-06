/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-oauth.h"
G_BEGIN_DECLS
/* The request contains no bearer token. Load only this immutable host's secret,
 * refresh expired tokens through verified OAuth if supplied, then send once. */
void gcal_conference_auth_http_send_async (GcalConferenceHttp *, GcalConferenceCredentials *, GcalConferenceOAuth *nullable_oauth, GcalConferenceConnection *, GcalConferenceHttpRequest *, GCancellable *, GAsyncReadyCallback, gpointer);
GcalConferenceHttpResponse *gcal_conference_auth_http_send_finish (GcalConferenceHttp *, GAsyncResult *, GError **);
G_END_DECLS
