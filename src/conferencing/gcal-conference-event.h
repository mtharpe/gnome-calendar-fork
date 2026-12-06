/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "gcal-event.h"
#include "gcal-conference-types.h"

G_BEGIN_DECLS

gboolean gcal_conference_event_validate_join_uri (const char *provider_id, const char *uri);

/* Presentation only: extracting public text never establishes ownership. */
gboolean gcal_conference_description_extract (const char *, char **out_description, char **out_uri);

gboolean gcal_conference_event_apply (GcalEvent *, const GcalConferenceResource *, GError **);
gboolean gcal_conference_event_remove (GcalEvent *, const GcalConferenceResource *, GError **);
/* Rewrites only an exact old-format block for the owned resource into the
 * current public text. No block, or the current block, is left unchanged;
 * any other conference text is a conflict. */
gboolean gcal_conference_event_migrate_legacy (GcalEvent *, const GcalConferenceResource *, GError **);
/* Call only after explicit replacement consent. Preserves user-authored notes. */
gboolean gcal_conference_event_prepare_replacement (GcalEvent *, const char *expected_uri, GError **);
/* Public link discovery never establishes ownership or hosting permission. */
char *gcal_conference_event_dup_join_uri (GcalEvent *);
char *gcal_conference_component_dup_join_uri (ECalComponent *);

G_END_DECLS
