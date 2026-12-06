/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <libedataserver/libedataserver.h>
#include "gcal-conference-types.h"

G_BEGIN_DECLS

char *gcal_conference_accounts_resolve         (ESourceRegistry *registry,
                                               ESource         *source,
                                               GError         **error);
/* The source model is an immutable snapshot of the registry during resolution. */
char *gcal_conference_accounts_resolve_sources (GListModel      *sources,
                                               ESource         *source,
                                               GError         **error);

G_END_DECLS
