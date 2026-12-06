/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "gcal-calendar-write.h"

G_BEGIN_DECLS

/* Not installed: for the write backend's own tests and test backends. */

/* How long an online-only write waits for a calendar that is online but not
 * yet connected (#49): at most @total_ms in all, and @settle_ms after EDS's
 * refresh returned while the calendar still reads not connected. Defaults:
 * 30000 and 5000. */
void gcal_calendar_write_backend_set_reconnect_bounds (GcalCalendarWriteBackend *self, guint total_ms, guint settle_ms);

/* The online-only check of run_online_async, on its own: TRUE once @calendar
 * (and @nullable_target, a move's other calendar) can take a write now,
 * waiting as that write does for a calendar only waiting to connect; else
 * the error that write would give, writing nothing. A test backend sends
 * its own writes after it. */
void gcal_calendar_write_backend_await_reachable_async (GcalCalendarWriteBackend *self, GcalCalendar *calendar,
                                                       GcalCalendar *nullable_target, GCancellable *cancellable,
                                                       GAsyncReadyCallback callback, gpointer data);
gboolean gcal_calendar_write_backend_await_reachable_finish (GcalCalendarWriteBackend *self, GAsyncResult *result, GError **error);

G_END_DECLS
