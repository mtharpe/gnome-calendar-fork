/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-manager.h"
#include <adwaita.h>
G_BEGIN_DECLS
#define GCAL_TYPE_CONFERENCE_SETTINGS (gcal_conference_settings_get_type ())
G_DECLARE_FINAL_TYPE (GcalConferenceSettings, gcal_conference_settings, GCAL, CONFERENCE_SETTINGS, AdwPreferencesDialog)
GtkWidget *gcal_conference_settings_new (GcalConferenceManager *);
G_END_DECLS
