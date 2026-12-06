/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-auth-http.h"
#include "gcal-conference-provider.h"
G_BEGIN_DECLS
#define GCAL_TEAMS_SCOPES "openid profile email offline_access User.Read OnlineMeetings.ReadWrite"
GcalConferenceProvider *gcal_conference_teams_new (GcalConferenceHttp *, GcalConferenceCredentials *);
GcalConferenceProvider *gcal_conference_teams_new_full (GcalConferenceHttp *, GcalConferenceCredentials *, GcalConferenceOAuth *, const char *public_client_id, const char *redirect_uri, const char *nullable_restricted_tenant, gboolean live_verified);
gboolean gcal_conference_teams_register_oauth (GcalConferenceOAuth *, const char *public_client_id, const char *redirect_uri, const char *nullable_restricted_tenant, gboolean live_verified, GError **);
G_END_DECLS
