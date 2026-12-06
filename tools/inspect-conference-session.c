/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-web-flow.h"
#include "gcal-conference-zoom-web.h"
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>

typedef struct
{
  GMainLoop *loop;
  const char *report;
  int status;
  GcalConferenceWebFlow *flow;
} Inspection;
static void on_inspected (GObject *source, GAsyncResult *result, gpointer data);
static void
on_connected (GObject *source, GAsyncResult *result, gpointer data)
{
  Inspection *inspection = data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = gcal_conference_provider_connect_finish (GCAL_CONFERENCE_PROVIDER (source), result, &error);
  gboolean disable_sync = g_strcmp0 (g_getenv ("CALENDAR_INSPECTION_DISABLE_SYNC"), "1") == 0;
  if (connection && (disable_sync || g_strcmp0 (g_getenv ("CALENDAR_INSPECTION_PREFLIGHT"), "1") == 0))
    {
      g_autoptr (GBytes) protocol = g_resources_lookup_data ("/org/gnome/calendar/conferencing/providers/zoom-web-protocol.js", G_RESOURCE_LOOKUP_FLAGS_NONE, &error);
      g_autofree char *probe = NULL;
      if (protocol && g_file_get_contents (disable_sync ? GCAL_INSPECTION_DISABLE_SYNC : GCAL_INSPECTION_PREFLIGHT, &probe, NULL, &error))
        {
          g_autoptr (JsonBuilder) builder = json_builder_new ();
          json_builder_begin_object (builder);
          json_builder_set_member_name (builder, "subject");
          json_builder_add_string_value (builder, gcal_conference_connection_get_subject (connection));
          json_builder_set_member_name (builder, "module");
          json_builder_begin_object (builder);
          json_builder_set_member_name (builder, "prefix");
          json_builder_add_string_value (builder, GCAL_ZOOM_WEB_SCHEDULER_MODULE_PREFIX);
          json_builder_set_member_name (builder, "wrappers");
          json_builder_add_string_value (builder, GCAL_ZOOM_WEB_SCHEDULER_WRAPPERS);
          json_builder_end_object (builder);
          json_builder_end_object (builder);
          g_autoptr (JsonNode) node = json_builder_get_root (builder);
          g_autofree char *expected = json_to_string (node, FALSE);
          gsize size;
          const char *bytes = g_bytes_get_data (protocol, &size);
          g_autofree char *script = g_strdup_printf ("const protocol=(\n%.*s\n); const expected=%s; const loadClient=url=>import(url);\n%s", (int) size, bytes, expected, probe);
          gcal_conference_web_flow_run_page_async (inspection->flow, "c898013e-1d5e-4bc8-bb32-bac760d15ec9",
                                                   disable_sync ? "https://zoom.us/profile/setting?tab=zoomMailCalendar" : "https://zoom.us/meeting/schedule",
                                                   script, FALSE, disable_sync, NULL, 30, NULL, on_inspected, inspection);
          return;
        }
      g_printerr ("Read-only preparation resources are unavailable.\n");
      g_main_loop_quit (inspection->loop);
      return;
    }
  if (connection && g_file_set_contents_full (inspection->report, "{\"connectionVerified\":true}", -1,
                                              G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error))
    {
      inspection->status = 0;
      g_print ("Native Zoom account binding verified. No identity values were recorded and no meetings were changed.\n");
    }
  else
    {
      g_printerr ("Native account verification did not complete (%s:%d).\n",
                  error ? g_quark_to_string (error->domain) : "unknown", error ? error->code : 0);
    }
  g_main_loop_quit (inspection->loop);
}
static void
on_inspected (GObject *source, GAsyncResult *result, gpointer data)
{
  Inspection *inspection = data;
  g_autoptr (GError) error = NULL;
  g_autofree char *json = gcal_conference_web_flow_run_finish (GCAL_CONFERENCE_WEB_FLOW (source), result, &error);
  if (json && g_file_set_contents_full (inspection->report, json, -1,
                                        G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error))
    {
      inspection->status = 0;
      if (g_strcmp0 (g_getenv ("CALENDAR_INSPECTION_DISABLE_SYNC"), "1") == 0)
        g_print ("Zoom sync-setting verification report saved. No meetings were created or changed.\n");
      else
        g_print ("Read-only inspection report saved. No identity values, cookies or tokens were recorded.\n");
    }
  else
    /* Never forward provider error content or URLs to the development log. */
    g_printerr ("Profile inspection did not complete (%s:%d). No meetings were created or changed.\n",
                error ? g_quark_to_string (error->domain) : "unknown", error ? error->code : 0);
  g_main_loop_quit (inspection->loop);
}
int
main (int argc, char **argv)
{
  if ((!g_file_test ("/run/.containerenv", G_FILE_TEST_EXISTS) &&
       !g_file_test ("/.dockerenv", G_FILE_TEST_EXISTS)) ||
      argc != 3)
    {
      g_printerr ("Run inside the development container: inspect-conference-session PRIVATE_PROFILE_ROOT REPORT_FILE\n");
      return 2;
    }
  gtk_init ();
  g_autoptr (GError) error = NULL;
  g_autoptr (GFile) root = g_file_new_for_commandline_arg (argv[1]);
  g_autoptr (GcalConferenceWebSessions) sessions = gcal_conference_web_sessions_new (root, &error);
  g_autofree char *schema = NULL;
  g_autofree char *probe = NULL;
  if (!sessions || !g_file_get_contents (GCAL_INSPECTION_SCHEMA, &schema, NULL, &error) ||
      !g_file_get_contents (GCAL_INSPECTION_PROBE, &probe, NULL, &error))
    {
      g_printerr ("Private inspection resources are unavailable.\n");
      return 1;
    }
  gboolean schedule = g_strcmp0 (g_getenv ("CALENDAR_INSPECTION_SCHEDULE"), "1") == 0;
  gboolean settings = g_strcmp0 (g_getenv ("CALENDAR_INSPECTION_SETTINGS"), "1") == 0;
  const char *wait_for_scheduler = "const deadline=Date.now()+15000; while(!document.querySelector('input#topic') && Date.now()<deadline) await new Promise(resolve=>setTimeout(resolve,250));\n";
  g_autofree char *script = g_strconcat (schedule ? wait_for_scheduler : settings ? "await new Promise(resolve=>setTimeout(resolve,5000));\n"
                                                                                  : "",
                                         schema, "\n", probe, NULL);
  g_autoptr (GcalConferenceWebFlow) flow = gcal_conference_web_flow_new (sessions);
  g_autoptr (GMainLoop) loop = g_main_loop_new (NULL, FALSE);
  Inspection inspection = { loop, argv[2], 1, flow };
  /* A dedicated developer profile, never the installed Calendar/browser profile.
   * No conference connection, account assignment or ownership record is written. */
  gboolean interactive = g_strcmp0 (g_getenv ("CALENDAR_INSPECTION_HEADLESS"), "1") != 0;
  g_autoptr (GcalConferenceProvider) provider = NULL;
  if (g_strcmp0 (g_getenv ("CALENDAR_INSPECTION_CONNECT"), "1") == 0 ||
      g_strcmp0 (g_getenv ("CALENDAR_INSPECTION_PREFLIGHT"), "1") == 0 ||
      g_strcmp0 (g_getenv ("CALENDAR_INSPECTION_DISABLE_SYNC"), "1") == 0)
    {
      provider = gcal_conference_zoom_web_new (sessions);
      gcal_conference_provider_connect_async (provider, "c898013e-1d5e-4bc8-bb32-bac760d15ec9", NULL, NULL, on_connected, &inspection);
      g_main_loop_run (loop);
      return inspection.status;
    }
  gcal_conference_web_flow_run_page_async (flow, "c898013e-1d5e-4bc8-bb32-bac760d15ec9",
                                           schedule ? "https://zoom.us/meeting/schedule" : settings ? "https://zoom.us/profile/setting"
                                                                                                    : "https://zoom.us/profile",
                                           script, interactive, FALSE,
                                           NULL, 30, NULL, on_inspected, &inspection);
  g_main_loop_run (loop);
  return inspection.status;
}
