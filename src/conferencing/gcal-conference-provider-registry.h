/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-manager.h"
#include "gcal-conference-oauth.h"
G_BEGIN_DECLS
/* Includes unverified built-in strategies with zero hosting capabilities so
 * Settings can distinguish sign-in availability from meeting readiness. */
GListModel *gcal_conference_provider_registry_new (GcalConferenceHttp *, GcalConferenceCredentials *, GcalConferenceOAuth *);
void gcal_conference_provider_registry_attach (GListModel *, GcalConferenceManager *);
G_END_DECLS
