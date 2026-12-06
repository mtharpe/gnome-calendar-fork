/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-utils.h"
G_DEFINE_AUTOPTR_CLEANUP_FUNC (ICalComponent, g_object_unref)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (ICalProperty, g_object_unref)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (ICalParameter, g_object_unref)
ICalParameterPartstat gcal_reminder_get_response (ICalComponent *, const char *email);
gboolean gcal_reminder_set_response (ICalComponent *, const char *, ICalParameterPartstat);
gboolean gcal_reminder_lookup_current (ECalClient *, ICalComponent *, ICalComponent **, GCancellable *, GError **);
char *gcal_reminder_dup_account_email (ECalClient *);
GDateTime *gcal_reminder_datetime (gint64 seconds);
