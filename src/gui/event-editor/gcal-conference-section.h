/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-manager.h"
#include "gcal-event-editor-section.h"
G_BEGIN_DECLS
#define GCAL_TYPE_CONFERENCE_SECTION (gcal_conference_section_get_type ())
G_DECLARE_FINAL_TYPE (GcalConferenceSection, gcal_conference_section, GCAL, CONFERENCE_SECTION, GcalEventEditorSection)
void gcal_conference_section_load_event (GcalConferenceSection *, GcalConferenceManager *, GcalEvent *, gboolean is_new, gboolean writable);
void gcal_conference_section_set_target_calendar (GcalConferenceSection *, GcalCalendar *);
GcalConferenceChoice *gcal_conference_section_dup_choice (GcalConferenceSection *);
void gcal_conference_section_set_busy (GcalConferenceSection *, gboolean);
GListModel *gcal_conference_section_get_connections (GcalConferenceSection *);
gboolean gcal_conference_section_select_connection (GcalConferenceSection *, const char *uuid, GError **);
gboolean gcal_conference_section_validate (GcalConferenceSection *, GError **);
gboolean gcal_conference_section_needs_external_confirmation (GcalConferenceSection *);
void gcal_conference_section_show_message (GcalConferenceSection *, const char *);
G_END_DECLS
