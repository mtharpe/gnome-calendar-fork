/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-provider-registry.h"
#include "config.h"
#include "gcal-conference-meet.h"
#include "gcal-conference-teams.h"
#include "gcal-conference-zoom.h"
#include "gcal-conference-zoom-web.h"
#include "gcal-conference-calendar-service.h"
GListModel *
gcal_conference_provider_registry_new (GcalConferenceHttp *http, GcalConferenceCredentials *credentials, GcalConferenceOAuth *oauth)
{
  GListStore *providers = g_list_store_new (G_TYPE_OBJECT);
  /* Normal sign-in uses Zoom's private website session or the selected calendar's
   * workstation grant. Keep their live-verification flags independent from the
   * optional registered standalone API adapters. */
  gboolean api = g_str_equal (CONFERENCE_AUTH_MODE, "oauth");
  g_autoptr (GcalConferenceProvider) zoom = gcal_conference_zoom_new_full (http, credentials, oauth,
                                                                           CONFERENCE_ZOOM_CLIENT_ID, CONFERENCE_ZOOM_REDIRECT_URI, api && CONFERENCE_ZOOM_LIVE_VERIFIED);
  if (!api)
    {
      g_autofree char *path = g_build_filename (g_get_user_data_dir (), APPLICATION_ID, "conferencing", "web", NULL);
      g_autoptr (GFile) root = g_file_new_for_path (path);
      g_autoptr (GcalConferenceWebSessions) sessions = gcal_conference_web_sessions_new (root, NULL);
      if (sessions)
        {
          g_clear_object (&zoom);
          zoom = gcal_conference_zoom_web_new_full (sessions, CONFERENCE_ZOOM_LOCAL_VERIFIED);
        }
    }
  g_list_store_append (providers, zoom);
  g_autoptr (GcalConferenceProvider) meet = gcal_conference_meet_new_full (http, credentials, oauth,
                                                                           CONFERENCE_MEET_CLIENT_ID, CONFERENCE_MEET_REDIRECT_URI, api && CONFERENCE_MEET_LIVE_VERIFIED);
  g_autoptr (GcalConferenceProvider) teams = gcal_conference_teams_new_full (http, credentials, oauth,
                                                                             CONFERENCE_TEAMS_CLIENT_ID, CONFERENCE_TEAMS_REDIRECT_URI, CONFERENCE_TEAMS_TENANT, api && CONFERENCE_TEAMS_LIVE_VERIFIED);
  if (!api)
    {
      g_autoptr (GcalConferenceWorkstation) workstation = gcal_conference_workstation_new (http, NULL);
      g_clear_object (&meet);
      meet = GCAL_CONFERENCE_PROVIDER (gcal_conference_calendar_service_new ("meet", workstation, CONFERENCE_MEET_CALENDAR_VERIFIED));
      g_clear_object (&teams);
      teams = GCAL_CONFERENCE_PROVIDER (gcal_conference_calendar_service_new ("teams", workstation, CONFERENCE_TEAMS_CALENDAR_VERIFIED));
    }
  g_list_store_append (providers, meet);
  g_list_store_append (providers, teams);
  return G_LIST_MODEL (providers);
}
void
gcal_conference_provider_registry_attach (GListModel *providers, GcalConferenceManager *manager)
{
  for (guint i = 0; i < g_list_model_get_n_items (providers); i++)
    {
      g_autoptr (GcalConferenceProvider) provider = g_list_model_get_item (providers, i);
      gcal_conference_manager_add_provider (manager, provider);
    }
}
