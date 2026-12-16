/* gcal-reminders.h
 *
 * Event reminders as notifications with snooze (gnome-calendar-zoom).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <gio/gio.h>
#include "gcal-recurrence.h"

G_BEGIN_DECLS

#define GCAL_TYPE_REMINDERS (gcal_reminders_get_type ())
G_DECLARE_FINAL_TYPE (GcalReminders, gcal_reminders, GCAL, REMINDERS, GObject)

GcalReminders *gcal_reminders_new (GApplication *application);

void gcal_reminders_withdraw_event (GApplication          *application,
                                    const gchar           *source_uid,
                                    const gchar           *uid,
                                    const gchar           *rid,
                                    gint64                 occur_start,
                                    GcalRecurrenceModType  mod);

void gcal_reminders_stop (GcalReminders *);
G_END_DECLS
