/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <gio/gio.h>
G_BEGIN_DECLS
/* Balanced operation holds retain the application until completion, including
 * after its windows close. Release only after writes finish or recovery state
 * has been recorded. All calls belong on the application's main context. */
void gcal_application_operation_hold (GApplication *application);
void gcal_application_operation_release (GApplication *application);
/* Explicit quit waits for operation holds, regardless of background reminder
 * holds. New operations begun before the last release are included. */
void gcal_application_quit_when_idle (GApplication *application);
G_END_DECLS
