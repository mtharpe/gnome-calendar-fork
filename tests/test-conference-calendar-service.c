/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-calendar-payload.h"
#include "gcal-conference-calendar-service.h"
#include <json-glib/json-glib.h>
#define UUID "887a2fba-60a5-4f88-91ce-c1a113f2732b"
/* Test-only upstream-compatible ESource extension serialization. */
typedef struct
{
  ESourceExtension parent;
  char *id;
} TestM365Folder;
typedef ESourceExtensionClass TestM365FolderClass;
G_DEFINE_TYPE (TestM365Folder, test_m365_folder, E_TYPE_SOURCE_EXTENSION)
static void
folder_set (GObject *o, guint id, const GValue *value, GParamSpec *p)
{
  TestM365Folder *f = (TestM365Folder *) o;
  g_free (f->id);
  f->id = g_value_dup_string (value);
}
static void
folder_get (GObject *o, guint id, GValue *value, GParamSpec *p)
{
  g_value_set_string (value, ((TestM365Folder *) o)->id);
}
static void
folder_finalize (GObject *o)
{
  g_free (((TestM365Folder *) o)->id);
  G_OBJECT_CLASS (test_m365_folder_parent_class)->finalize (o);
}
static void
test_m365_folder_init (TestM365Folder *f)
{
}
static void
test_m365_folder_class_init (TestM365FolderClass *c)
{
  GObjectClass *o = G_OBJECT_CLASS (c);
  o->set_property = folder_set;
  o->get_property = folder_get;
  o->finalize = folder_finalize;
  E_SOURCE_EXTENSION_CLASS (c)->name = "Microsoft365 Folder";
  g_object_class_install_property (o, 1, g_param_spec_string ("id", "ID", "ID", NULL, G_PARAM_READWRITE | E_SOURCE_PARAM_SETTING));
}
typedef struct
{
  GcalConferenceHttp parent;
  guint writes, requests, mode;
  gboolean changed;
  guint recurrence_kind;
  gboolean series, server_series, change_rule, expected_conflict, concurrent_rule;
  gboolean attendee_metadata, edit_attendees;
  /* #29 R7: the event had a ten-minute popup, which the edit removed
   * (removed_alarm) or kept (kept_alarm). */
  gboolean removed_alarm, kept_alarm;
  gboolean exported_attendee_parameters;
  gboolean converting, converted_series;
  guint conversion_reject;
} TestHttp;
typedef GcalConferenceHttpClass TestHttpClass;
G_DEFINE_TYPE (TestHttp, test_http, GCAL_TYPE_CONFERENCE_HTTP)
static GBytes *
response_json (TestHttp *self, const char *json)
{
  g_autoptr (JsonParser) parser = json_parser_new ();
  if (self->server_series && *json && json_parser_load_from_data (parser, json, -1, NULL))
    {
      JsonObject *o = json_node_get_object (json_parser_get_root (parser));
      if (json_object_has_member (o, "organizer") && json_object_has_member (o, "id"))
        {
          JsonArray *rules = json_array_new ();
          json_array_add_string_element (rules, self->converting && self->writes ? "RRULE:FREQ=WEEKLY;BYDAY=SU" : self->concurrent_rule ? "RRULE:FREQ=DAILY;COUNT=20" : "RRULE:FREQ=DAILY");
          json_object_set_array_member (o, "recurrence", rules);
          g_autofree char *body = json_to_string (json_parser_get_root (parser), FALSE);
          return g_bytes_new (body, strlen (body));
        }
    }
  return g_bytes_new (json, strlen (json));
}
static void
send_http (GcalConferenceHttp *http, GcalConferenceHttpRequest *request, GCancellable *cancel, GAsyncReadyCallback cb, gpointer data)
{
  TestHttp *self = (TestHttp *) http;
  g_autoptr (GTask) task = g_task_new (http, cancel, cb, data);
  g_task_set_source_tag (task, gcal_conference_http_send_async);
  self->requests++;
  const char *uri = gcal_conference_http_request_get_uri (request);
  const char *json;
  guint status = 200;
  if (g_str_equal (uri, "https://www.googleapis.com/oauth2/v2/userinfo"))
    json = "{\"id\":\"111111\",\"email\":\"first@example.org\"}";
  else if (g_str_equal (uri, "https://graph.microsoft.com/v1.0/me?$select=id,mail,userPrincipalName,displayName"))
    json = "{\"id\":\"44739b36-d7fb-4c39-a370-e13e888fd78d\",\"mail\":\"person@example.org\"}";
  else if (g_str_equal (uri, "https://graph.microsoft.com/v1.0/organization?$select=id"))
    json = "{\"value\":[{\"id\":\"d4023924-ab8f-4ed7-a530-e26a4557139a\"}]}";
  else if (self->mode == 10 || self->mode == 11 || self->mode == 12)
    {
      if (g_str_equal (gcal_conference_http_request_get_method (request), "GET"))
        {
          if (strstr (uri, "/events/"))
            {
              json = "{\"id\":\"graph-event-id\",\"@odata.etag\":\"graph-etag\",\"isOrganizer\":true,\"organizer\":{\"emailAddress\":{\"address\":\"person@example.org\"}},\"isOnlineMeeting\":true,\"onlineMeeting\":{\"joinUrl\":\"https://teams.microsoft.com/l/meetup-join/fixture\"},\"body\":{\"contentType\":\"html\",\"content\":\"Original notes<br>server meeting blob\"},\"subject\":\"Planning\",\"location\":{\"displayName\":\"\"},\"start\":{\"dateTime\":\"2026-11-08T10:00:00.0000000\",\"timeZone\":\"UTC\"},\"end\":{\"dateTime\":\"2026-11-08T11:00:00.0000000\",\"timeZone\":\"UTC\"},\"attendees\":[{\"emailAddress\":{\"address\":\"alex@example.org\"},\"type\":\"required\",\"status\":{\"response\":\"accepted\"}}],\"isReminderOn\":false,\"responseRequested\":true,\"sensitivity\":\"normal\",\"showAs\":\"busy\"}";
            }
          else
            {
              g_assert_cmpstr (uri, ==, "https://graph.microsoft.com/v1.0/me/calendars/graph-selected");
              json = "{\"id\":\"graph-selected\",\"owner\":{\"address\":\"person@example.org\"},\"canEdit\":true,\"allowedOnlineMeetingProviders\":[\"teamsForBusiness\"]}";
            }
        }
      else
        {
          if (g_str_equal (gcal_conference_http_request_get_method (request), "DELETE"))
            {
              self->writes++;
              g_autoptr (GBytes) bytes = g_bytes_new_static ("", 0);
              g_task_return_pointer (task, gcal_conference_http_response_new (204, NULL, bytes), (GDestroyNotify) gcal_conference_http_response_free);
              return;
            }
          if (self->mode == 11 || self->mode == 12)
            {
              g_assert_cmpstr (gcal_conference_http_request_get_method (request), ==, "PATCH");
              g_assert_cmpstr (gcal_conference_http_request_get_if_match (request), ==, "graph-etag");
              gsize n;
              const char *data = g_bytes_get_data (gcal_conference_http_request_get_body (request), &n);
              g_autoptr (JsonParser) parser = json_parser_new ();
              g_assert_true (json_parser_load_from_data (parser, data, n, NULL));
              JsonObject *payload = json_node_get_object (json_parser_get_root (parser));
              g_assert_false (json_object_has_member (payload, "body"));
              g_assert_false (json_object_has_member (payload, "attendees"));
            }
          else
            {
              g_assert_cmpstr (gcal_conference_http_request_get_method (request), ==, "POST");
              g_assert_cmpstr (uri, ==, "https://graph.microsoft.com/v1.0/me/calendars/graph-selected/events");
            }
          self->writes++;
          json = "{\"id\":\"graph-event-id\",\"isOrganizer\":true,\"organizer\":{\"emailAddress\":{\"address\":\"person@example.org\"}},\"isOnlineMeeting\":true,\"onlineMeeting\":{\"joinUrl\":\"https://teams.microsoft.com/l/meetup-join/fixture\"}}";
        }
    }
  else if ((self->mode == 8 || self->mode == 9) && g_str_equal (gcal_conference_http_request_get_method (request), "GET") && strstr (uri, "/events/"))
    {
      g_assert_cmpstr (uri, ==, "https://www.googleapis.com/calendar/v3/calendars/first%40example.org/events/gcal887a2fba60a54f8891cec1a113f2732b");
      json = "{\"id\":\"gcal887a2fba60a54f8891cec1a113f2732b\",\"iCalUID\":\"server-uid@google.com\",\"organizer\":{\"self\":true},\"hangoutLink\":\"https://meet.google.com/abc-defg-hij\",\"extendedProperties\":{\"private\":{\"gcalOperation\":\"887a2fba-60a5-4f88-91ce-c1a113f2732b\"}}}";
    }
  else if (g_str_equal (gcal_conference_http_request_get_method (request), "GET"))
    {
      if (strstr (uri, "/users/me/calendarList/"))
        {
          json = self->mode == 2 ? "{\"id\":\"first@example.org\",\"accessRole\":\"writer\"}" : "{\"id\":\"first@example.org\",\"accessRole\":\"owner\"}";
        }
      else
        {
          g_assert_cmpstr (uri, ==, "https://www.googleapis.com/calendar/v3/calendars/first%40example.org/events/exact-id");
          json = self->mode == 7 ? "{\"id\":\"exact-id\",\"iCalUID\":\"old-uid\",\"etag\":\"etag-1\",\"organizer\":{\"self\":true},\"hangoutLink\":\"https://meet.google.com/abc-defg-hij\",\"summary\":\"Changed elsewhere\",\"start\":{\"dateTime\":\"2026-11-08T10:00:00+00:00\"},\"end\":{\"dateTime\":\"2026-11-08T11:00:00+00:00\"},\"reminders\":{\"useDefault\":false}}" : "{\"id\":\"exact-id\",\"iCalUID\":\"old-uid\",\"etag\":\"etag-1\",\"organizer\":{\"self\":true},\"hangoutLink\":\"https://meet.google.com/abc-defg-hij\",\"summary\":\"Planning\",\"description\":\"User original notes\\nServer-owned footer\",\"start\":{\"dateTime\":\"2026-11-08T10:00:00+00:00\"},\"end\":{\"dateTime\":\"2026-11-08T11:00:00+00:00\"},\"reminders\":{\"useDefault\":false}}";
        }
    }
  else
    {
      if (self->mode == 6)
        {
          g_assert_cmpstr (gcal_conference_http_request_get_method (request), ==, "PATCH");
          g_assert_cmpstr (gcal_conference_http_request_get_if_match (request), ==, "etag-1");
          g_assert_cmpstr (uri, ==, "https://www.googleapis.com/calendar/v3/calendars/first%40example.org/events/exact-id?conferenceDataVersion=1&sendUpdates=all");
          gsize n;
          const char *body = g_bytes_get_data (gcal_conference_http_request_get_body (request), &n);
          g_autoptr (JsonParser) parser = json_parser_new ();
          g_assert_true (json_parser_load_from_data (parser, body, n, NULL));
          g_assert_false (json_object_has_member (json_node_get_object (json_parser_get_root (parser)), "description"));
          JsonObject *payload = json_node_get_object (json_parser_get_root (parser));
          if (self->converting)
            {
              JsonArray *rules = json_object_get_array_member (payload, "recurrence");
              g_assert_nonnull (rules);
              g_assert_cmpuint (json_array_get_length (rules), ==, self->converted_series ? 1 : 0);
              if (self->converted_series) g_assert_cmpstr (json_array_get_string_element (rules, 0), ==, "RRULE:FREQ=WEEKLY;BYDAY=SU");
            }
          else if (self->series)
            {
              g_assert_cmpint (json_object_has_member (payload, "recurrence"), ==, self->change_rule);
              if (self->change_rule)
                g_assert_nonnull (strstr (json_array_get_string_element (json_object_get_array_member (payload, "recurrence"), 0), "COUNT=10"));
            }
          if (self->removed_alarm)
            {
              /* A PATCH keeps what it omits: the removal must be said. */
              g_test_message ("PATCH after removing the last reminder has reminders=%d", json_object_has_member (payload, "reminders"));
              g_assert_true (json_object_has_member (payload, "reminders"));
              JsonObject *reminders = json_object_get_object_member (payload, "reminders");
              g_assert_false (json_object_get_boolean_member (reminders, "useDefault"));
              g_assert_true (json_object_has_member (reminders, "overrides"));
              g_assert_cmpuint (json_array_get_length (json_object_get_array_member (reminders, "overrides")), ==, 0);
            }
          /* An edit unrelated to reminders, of an event that had none, says
           * nothing about them: Google keeps its default or none (#29 R7). */
          if (!self->removed_alarm && !self->kept_alarm)
            g_assert_false (json_object_has_member (payload, "reminders"));
          if (self->kept_alarm)
            {
              JsonObject *reminders = json_object_get_object_member (payload, "reminders");
              g_assert_nonnull (reminders);
              g_assert_cmpuint (json_array_get_length (json_object_get_array_member (reminders, "overrides")), ==, 1);
            }
          if (self->attendee_metadata && !self->edit_attendees)
            g_assert_false (json_object_has_member (payload, "attendees"));
          if (self->attendee_metadata && self->edit_attendees)
            {
              JsonArray *attendees = json_object_get_array_member (payload, "attendees");
              g_assert_cmpuint (json_array_get_length (attendees), ==, 2);
              JsonObject *existing = json_array_get_object_element (attendees, 0);
              g_assert_cmpstr (json_object_get_string_member (existing, "comment"), ==, "Bring notes");
              g_assert_cmpint (json_object_get_int_member (existing, "additionalGuests"), ==, 2);
            }
          self->writes++;
          if (self->converting) self->server_series = self->conversion_reject == 7 ? !self->converted_series : self->converted_series;
          json = "{\"id\":\"exact-id\",\"iCalUID\":\"old-uid\",\"organizer\":{\"self\":true},\"hangoutLink\":\"https://meet.google.com/abc-defg-hij\"}";
          g_autoptr (GBytes) bytes = response_json (self, json);
          g_task_return_pointer (task, gcal_conference_http_response_new (200, NULL, bytes), (GDestroyNotify) gcal_conference_http_response_free);
          return;
        }
      if (self->mode == 5)
        {
          g_assert_cmpstr (gcal_conference_http_request_get_method (request), ==, "DELETE");
          g_assert_cmpstr (gcal_conference_http_request_get_if_match (request), ==, "etag-1");
          self->writes++;
          g_autoptr (GBytes) bytes = g_bytes_new_static ("", 0);
          g_task_return_pointer (task, gcal_conference_http_response_new (204, NULL, bytes), (GDestroyNotify) gcal_conference_http_response_free);
          return;
        }
      g_assert_cmpstr (gcal_conference_http_request_get_method (request), ==, "POST");
      g_assert_cmpstr (uri, ==, "https://www.googleapis.com/calendar/v3/calendars/first%40example.org/events?conferenceDataVersion=1&sendUpdates=all");
      if (self->series)
        {
          g_autoptr (JsonParser) parser = json_parser_new ();
          gsize n;
          const char *body = g_bytes_get_data (gcal_conference_http_request_get_body (request), &n);
          g_assert_true (json_parser_load_from_data (parser, body, n, NULL));
          JsonArray *rules = json_object_get_array_member (json_node_get_object (json_parser_get_root (parser)), "recurrence");
          g_assert_cmpuint (json_array_get_length (rules), ==, 1);
          g_assert_cmpstr (json_array_get_string_element (rules, 0), ==, "RRULE:FREQ=DAILY");
        }
      self->writes++;
      json = "{\"id\":\"gcal887a2fba60a54f8891cec1a113f2732b\",\"iCalUID\":\"server-uid@google.com\",\"organizer\":{\"self\":true},\"hangoutLink\":\"https://meet.google.com/abc-defg-hij\",\"extendedProperties\":{\"private\":{\"gcalOperation\":\"887a2fba-60a5-4f88-91ce-c1a113f2732b\"}}}";
    }
  if (self->mode == 8 && g_str_equal (gcal_conference_http_request_get_method (request), "POST"))
    status = 409;
  if (self->mode == 9 && g_str_equal (gcal_conference_http_request_get_method (request), "POST"))
    json = "{\"id\":\"gcal887a2fba60a54f8891cec1a113f2732b\",\"conferenceData\":{\"createRequest\":{\"status\":{\"statusCode\":\"pending\"}}}}";
  if (self->mode == 3 && self->writes)
    json = "{\"id\":\"wrong\"}";
  if (self->mode == 4 && self->writes)
    status = 503;
  if (g_str_equal (gcal_conference_http_request_get_method (request), "GET") && strstr (uri, "/events/"))
    {
      g_autoptr (JsonParser) parser = json_parser_new ();
      g_assert_true (json_parser_load_from_data (parser, json, -1, NULL));
      JsonObject *event = json_node_get_object (json_parser_get_root (parser));
      if (self->mode == 11) json_object_set_string_member (event, "type", "singleInstance");
      if (self->removed_alarm || self->kept_alarm)
        {
          JsonObject *reminders = json_object_new (), *alarm = json_object_new ();
          JsonArray *overrides = json_array_new ();
          json_object_set_boolean_member (reminders, "useDefault", FALSE);
          json_object_set_string_member (alarm, "method", "popup");
          json_object_set_int_member (alarm, "minutes", 10);
          json_array_add_object_element (overrides, alarm);
          json_object_set_array_member (reminders, "overrides", overrides);
          json_object_set_object_member (event, "reminders", reminders);
        }
      switch (self->recurrence_kind)
        {
        case 1: { JsonArray *rules = json_array_new (); json_array_add_string_element (rules, "RRULE:FREQ=DAILY"); json_object_set_array_member (event, "recurrence", rules); break; }
        case 2: json_object_set_string_member (event, "recurringEventId", "series-id"); break;
        case 3: json_object_set_object_member (event, "originalStartTime", json_object_new ()); break;
        case 4: json_object_set_string_member (event, "type", "seriesMaster"); break;
        case 5: json_object_set_object_member (event, "recurrence", json_object_new ()); break;
        case 6: json_object_set_string_member (event, "seriesMasterId", "series-id"); break;
        }
      if (self->attendee_metadata)
        {
          JsonArray *attendees = json_array_new ();
          JsonObject *person = json_object_new ();
          json_object_set_string_member (person, "email", "alex@example.org");
          json_object_set_string_member (person, "responseStatus", "needsAction");
          json_object_set_string_member (person, "comment", "Bring notes");
          json_object_set_int_member (person, "additionalGuests", 2);
          json_array_add_object_element (attendees, person);
          json_object_set_array_member (event, "attendees", attendees);
        }
      g_autofree char *changed = json_to_string (json_parser_get_root (parser), FALSE);
      g_autoptr (GBytes) bytes = response_json (self, changed);
      g_task_return_pointer (task, gcal_conference_http_response_new (status, NULL, bytes), (GDestroyNotify) gcal_conference_http_response_free);
      return;
    }
  g_autoptr (GBytes) bytes = response_json (self, json);
  g_task_return_pointer (task, gcal_conference_http_response_new (status, NULL, bytes), (GDestroyNotify) gcal_conference_http_response_free);
}
static void
test_http_init (TestHttp *self)
{
}
static void
test_http_class_init (TestHttpClass *klass)
{
  klass->send_async = send_http;
}
typedef struct
{
  GDBusConnection *bus;
  GcalConferenceWorkstation *auth;
  TestHttp *http;
  guint root_id, token_id, tokens;
  gboolean disabled;
  const char *provider;
} Fixture;
static void
method (GDBusConnection *bus, const char *sender, const char *path, const char *interface, const char *name, GVariant *args, GDBusMethodInvocation *invocation, gpointer data)
{
  Fixture *f = data;
  if (g_str_equal (name, "GetAccessToken"))
    {
      f->tokens++;
      g_dbus_method_invocation_return_value (invocation, g_variant_new ("(si)", "fixture-secret", 3600));
      return;
    }
  g_assert_cmpstr (name, ==, "GetManagedObjects");
  GVariantBuilder objects, interfaces, properties, empty;
  g_variant_builder_init (&objects, G_VARIANT_TYPE ("a{oa{sa{sv}}}"));
  g_variant_builder_init (&interfaces, G_VARIANT_TYPE ("a{sa{sv}}"));
  g_variant_builder_init (&properties, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add (&properties, "{sv}", "Id", g_variant_new_string ("123"));
  g_variant_builder_add (&properties, "{sv}", "ProviderType", g_variant_new_string (f->provider));
  g_variant_builder_add (&properties, "{sv}", "CalendarDisabled", g_variant_new_boolean (f->disabled));
  g_variant_builder_add (&interfaces, "{s@a{sv}}", "org.gnome.OnlineAccounts.Account", g_variant_builder_end (&properties));
  g_variant_builder_init (&empty, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add (&interfaces, "{s@a{sv}}", "org.gnome.OnlineAccounts.OAuth2Based", g_variant_builder_end (&empty));
  g_variant_builder_init (&empty, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add (&interfaces, "{s@a{sv}}", "org.gnome.OnlineAccounts.Calendar", g_variant_builder_end (&empty));
  g_variant_builder_add (&objects, "{o@a{sa{sv}}}", "/org/gnome/OnlineAccounts/Accounts/123", g_variant_builder_end (&interfaces));
  g_dbus_method_invocation_return_value (invocation, g_variant_new ("(@a{oa{sa{sv}}})", g_variant_builder_end (&objects)));
}
static void
setup (Fixture *f, gconstpointer data)
{
  f->provider = "google";
  f->bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, NULL);
  g_assert_nonnull (f->bus);
  g_autoptr (GVariant) reply = g_dbus_connection_call_sync (f->bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName", g_variant_new ("(su)", "org.gnome.OnlineAccounts", 0), G_VARIANT_TYPE ("(u)"), 0, -1, NULL, NULL);
  g_assert_nonnull (reply);
  guint32 name_reply = 0;
  g_variant_get (reply, "(u)", &name_reply);
  g_assert_true (name_reply == 1 || name_reply == 4);
  const char *xml = "<node><interface name='org.freedesktop.DBus.ObjectManager'><method name='GetManagedObjects'><arg direction='out' type='a{oa{sa{sv}}}'/></method></interface><interface name='org.gnome.OnlineAccounts.OAuth2Based'><method name='GetAccessToken'><arg direction='out' type='s'/><arg direction='out' type='i'/></method></interface></node>";
  g_autoptr (GDBusNodeInfo) info = g_dbus_node_info_new_for_xml (xml, NULL);
  static const GDBusInterfaceVTable vtable = { .method_call = method };
  f->root_id = g_dbus_connection_register_object (f->bus, "/org/gnome/OnlineAccounts", info->interfaces[0], &vtable, f, NULL, NULL);
  f->token_id = g_dbus_connection_register_object (f->bus, "/org/gnome/OnlineAccounts/Accounts/123", info->interfaces[1], &vtable, f, NULL, NULL);
  f->http = g_object_new (test_http_get_type (), NULL);
  f->auth = gcal_conference_workstation_new (GCAL_CONFERENCE_HTTP (f->http), f->bus);
}
static void
teardown (Fixture *f, gconstpointer data)
{
  g_dbus_connection_unregister_object (f->bus, f->root_id);
  g_dbus_connection_unregister_object (f->bus, f->token_id);
  g_clear_object (&f->auth);
  g_clear_object (&f->http);
  g_clear_object (&f->bus);
}
static void
done (GObject *s, GAsyncResult *r, gpointer p)
{
  *(GAsyncResult **) p = g_object_ref (r);
}
static GAsyncResult *
wait_result (GAsyncResult **p)
{
  while (!*p)
    g_main_context_iteration (NULL, TRUE);
  return g_steal_pointer (p);
}
static GcalConferenceConnection *
connect_account (Fixture *f, const char *provider, const char *account, GError **error)
{
  GAsyncResult *pending = NULL;
  gcal_conference_workstation_connect_async (f->auth, provider, account, UUID, NULL, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  return gcal_conference_workstation_connect_finish (f->auth, result, error);
}
static void
create_event (Fixture *f, gconstpointer data)
{
  f->http->mode = GPOINTER_TO_UINT (data);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_account (f, "meet", "goa:123", &error);
  g_assert_no_error (error);
  g_autoptr (GcalConferenceCalendarService) service = gcal_conference_calendar_service_new ("meet", f->auth, TRUE);
  ESource *source = e_source_new_with_uid ("selected", NULL, NULL);
  e_source_resource_set_identity (e_source_get_extension (source, E_SOURCE_EXTENSION_RESOURCE), "first@example.org");
  ECalComponent *component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:local-uid\r\nDTSTART:20261108T100000Z\r\nDTEND:20261108T110000Z\r\nSUMMARY:Planning\r\nEND:VEVENT\r\n");
  if (f->http->series)
    i_cal_component_take_property (e_cal_component_get_icalcomponent (component), i_cal_property_new_from_string ("RRULE:FREQ=DAILY"));
  GAsyncResult *pending = NULL;
  gcal_conference_calendar_service_save_async (service, connection, "goa:123", source, component, NULL, NULL, UUID, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  g_autoptr (GcalConferenceCalendarReceipt) receipt = gcal_conference_calendar_service_save_finish (service, result, &error);
  if (f->http->mode >= 2 && f->http->mode <= 4)
    {
      g_assert_null (receipt);
      g_assert_error (error, GCAL_CONFERENCE_ERROR, (f->http->mode == 2 ? GCAL_CONFERENCE_ERROR_INELIGIBLE : GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME));
      g_assert_cmpuint (f->http->writes, ==, f->http->mode == 2 ? 0 : 1);
      g_object_unref (component);
      g_object_unref (source);
      return;
    }
  g_assert_no_error (error);
  g_assert_nonnull (receipt);
  g_assert_cmpint (!!(receipt->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK), ==, f->http->series);
  g_assert_cmpstr (receipt->event_uid, ==, "server-uid@google.com");
  g_assert_cmpstr (receipt->resource->remote_id, ==, "gcal887a2fba60a54f8891cec1a113f2732b");
  g_assert_cmpuint (f->http->writes, ==, 1);
  g_object_unref (component);
  g_object_unref (source);
}
static void
remove_event (Fixture *f, gconstpointer data)
{
  f->http->mode = 5;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_account (f, "meet", "goa:123", &error);
  g_assert_no_error (error);
  g_autoptr (GcalConferenceCalendarService) service = gcal_conference_calendar_service_new ("meet", f->auth, TRUE);
  ESource *source = e_source_new_with_uid ("selected", NULL, NULL);
  e_source_resource_set_identity (e_source_get_extension (source, E_SOURCE_EXTENSION_RESOURCE), "first@example.org");
  g_autoptr (GcalConferenceResource) resource = gcal_conference_resource_new ("meet", UUID, "111111", "https://accounts.google.com", "exact-id", "https://meet.google.com/abc-defg-hij", NULL);
  if (f->http->series) resource->capabilities |= GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
  GAsyncResult *pending = NULL;
  gcal_conference_calendar_service_remove_async (service, connection, "goa:123", source, resource, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  if (f->http->expected_conflict)
    {
      g_assert_false (gcal_conference_calendar_service_remove_finish (service, result, &error));
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
      g_assert_cmpuint (f->http->writes, ==, 0);
    }
  else
    {
      g_assert_true (gcal_conference_calendar_service_remove_finish (service, result, &error));
      g_assert_no_error (error);
      g_assert_cmpuint (f->http->writes, ==, 1);
    }
  g_object_unref (source);
}

static void
graph_create (Fixture *f, gconstpointer data)
{
  f->provider = "ms_graph";
  f->http->mode = 10;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_account (f, "teams", "goa:123", &error);
  g_assert_no_error (error);
  g_autoptr (GcalConferenceCalendarService) service = gcal_conference_calendar_service_new ("teams", f->auth, TRUE);
  g_type_ensure (test_m365_folder_get_type ());
  ESource *source = e_source_new_with_uid ("selected", NULL, NULL);
  e_source_backend_set_backend_name (e_source_get_extension (source, E_SOURCE_EXTENSION_CALENDAR), "microsoft365");
  g_object_set (e_source_get_extension (source, "Microsoft365 Folder"), "id", "graph-selected", NULL);
  ECalComponent *component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:local-uid\r\nDTSTART:20261108T100000Z\r\nDTEND:20261108T110000Z\r\nSUMMARY:Planning\r\nEND:VEVENT\r\n");
  GAsyncResult *pending = NULL;
  gcal_conference_calendar_service_save_async (service, connection, "goa:123", source, component, NULL, NULL, UUID, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  g_autoptr (GcalConferenceCalendarReceipt) receipt = gcal_conference_calendar_service_save_finish (service, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (receipt);
  g_assert_cmpstr (receipt->event_uid, ==, "graph-event-id");
  g_assert_cmpuint (f->http->writes, ==, 1);
  g_object_unref (source);
  g_object_unref (component);
}

static void
update_event (Fixture *f, gconstpointer data)
{
  f->http->mode = GPOINTER_TO_UINT (data);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_account (f, "meet", "goa:123", &error);
  g_assert_no_error (error);
  g_autoptr (GcalConferenceCalendarService) service = gcal_conference_calendar_service_new ("meet", f->auth, TRUE);
  ESource *source = e_source_new_with_uid ("selected", NULL, NULL);
  e_source_resource_set_identity (e_source_get_extension (source, E_SOURCE_EXTENSION_RESOURCE), "first@example.org");
  ECalComponent *before = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:old-uid\r\nDTSTART:20261108T100000Z\r\nDTEND:20261108T110000Z\r\nSUMMARY:Planning\r\nDESCRIPTION:User original notes\r\nEND:VEVENT\r\n");
  ECalComponent *desired = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:old-uid\r\nDTSTART:20261108T100000Z\r\nDTEND:20261108T110000Z\r\nSUMMARY:Updated\r\nDESCRIPTION:User original notes\r\nEND:VEVENT\r\n");
  if (f->http->removed_alarm || f->http->kept_alarm)
    {
      const char *alarm = "BEGIN:VALARM\r\nACTION:DISPLAY\r\nTRIGGER:-PT10M\r\nDESCRIPTION:Reminder\r\nEND:VALARM\r\n";
      i_cal_component_take_component (e_cal_component_get_icalcomponent (before), i_cal_component_new_from_string (alarm));
      if (f->http->kept_alarm)
        i_cal_component_take_component (e_cal_component_get_icalcomponent (desired), i_cal_component_new_from_string (alarm));
    }
  if (f->http->attendee_metadata)
    {
      const char *attendee = f->http->exported_attendee_parameters ? "ATTENDEE;X-NUM-GUESTS=2:mailto:alex@example.org" : "ATTENDEE:mailto:alex@example.org";
      i_cal_component_take_property (e_cal_component_get_icalcomponent (before), i_cal_property_new_from_string (attendee));
      i_cal_component_take_property (e_cal_component_get_icalcomponent (desired), i_cal_property_new_from_string (attendee));
      if (f->http->edit_attendees)
        i_cal_component_take_property (e_cal_component_get_icalcomponent (desired), i_cal_property_new_attendee ("mailto:new@example.org"));
    }
  g_autoptr (GcalConferenceResource) resource = gcal_conference_resource_new ("meet", UUID, "111111", "https://accounts.google.com", "exact-id", "https://meet.google.com/abc-defg-hij", NULL);
  if (f->http->series)
    {
      i_cal_component_take_property (e_cal_component_get_icalcomponent (before), i_cal_property_new_from_string ("RRULE:FREQ=DAILY"));
      resource->capabilities |= GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
    }
  if (f->http->converting ? f->http->converted_series : f->http->series)
    i_cal_component_take_property (e_cal_component_get_icalcomponent (desired), i_cal_property_new_from_string (f->http->converting ? "RRULE:FREQ=WEEKLY;BYDAY=SU" : f->http->change_rule ? "RRULE:FREQ=DAILY;COUNT=10" : "RRULE:FREQ=DAILY"));
  if (f->http->conversion_reject == 1) resource->capabilities ^= GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
  if (f->http->conversion_reject == 2 || f->http->conversion_reject == 3)
    i_cal_component_take_property (e_cal_component_get_icalcomponent (f->http->conversion_reject == 2 ? before : desired), i_cal_property_new_from_string ("RECURRENCE-ID:20261108T100000Z"));
  if (f->http->conversion_reject == 4)
    {
      i_cal_component_take_property (e_cal_component_get_icalcomponent (before), i_cal_property_new_from_string ("RRULE:FREQ=DAILY"));
      i_cal_component_take_property (e_cal_component_get_icalcomponent (before), i_cal_property_new_from_string ("RRULE:FREQ=WEEKLY"));
      resource->capabilities |= GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
    }
  if (f->http->conversion_reject == 5)
    i_cal_component_take_property (e_cal_component_get_icalcomponent (desired), i_cal_property_new_from_string ("RDATE;VALUE=PERIOD:20261109T100000Z/20261109T110000Z"));
  GAsyncResult *pending = NULL;
  gcal_conference_calendar_service_save_async (service, connection, "goa:123", source, desired, before, resource, UUID, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  g_autoptr (GcalConferenceCalendarReceipt) receipt = gcal_conference_calendar_service_save_finish (service, result, &error);
  if (f->http->mode == 7 || f->http->recurrence_kind || f->http->expected_conflict || f->http->conversion_reject)
    {
      g_assert_null (receipt);
      GcalConferenceError expected = f->http->conversion_reject >= 2 && f->http->conversion_reject <= 5 ? GCAL_CONFERENCE_ERROR_UNSUPPORTED
        : f->http->conversion_reject == 7 ? GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME : GCAL_CONFERENCE_ERROR_CONFLICT;
      g_assert_error (error, GCAL_CONFERENCE_ERROR, expected);
      g_assert_cmpuint (f->http->writes, ==, f->http->conversion_reject == 7 ? 1 : 0);
    }
  else
    {
      g_assert_no_error (error);
      g_assert_nonnull (receipt);
      g_assert_cmpint (!!(receipt->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK), ==, f->http->converting ? f->http->converted_series : f->http->series);
      g_assert_cmpstr (receipt->event_uid, ==, "old-uid");
      g_assert_cmpuint (f->http->writes, ==, 1);
    }
  g_object_unref (before);
  g_object_unref (desired);
  g_object_unref (source);
}

static void
graph_update_responses (Fixture *f, gconstpointer data)
{
  f->provider = "ms_graph";
  f->http->mode = GPOINTER_TO_UINT (data);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_account (f, "teams", "goa:123", &error);
  g_assert_no_error (error);
  g_autoptr (GcalConferenceCalendarService) service = gcal_conference_calendar_service_new ("teams", f->auth, TRUE);
  g_type_ensure (test_m365_folder_get_type ());
  ESource *source = e_source_new_with_uid ("selected", NULL, NULL);
  e_source_backend_set_backend_name (e_source_get_extension (source, E_SOURCE_EXTENSION_CALENDAR), "microsoft365");
  g_object_set (e_source_get_extension (source, "Microsoft365 Folder"), "id", "graph-selected", NULL);
  ECalComponent *before = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:graph-event-id\r\nDTSTART:20261108T100000Z\r\nDTEND:20261108T110000Z\r\nSUMMARY:Planning\r\nDESCRIPTION:Original notes\r\nATTENDEE;PARTSTAT=ACCEPTED;RSVP=TRUE:mailto:alex@example.org\r\nEND:VEVENT\r\n");
  g_autofree char *ics = g_strdup_printf ("BEGIN:VEVENT\r\nUID:graph-event-id\r\nDTSTART:20261108T100000Z\r\nDTEND:20261108T110000Z\r\nSUMMARY:Updated\r\nDESCRIPTION:Original notes\r\nATTENDEE;PARTSTAT=%s;RSVP=TRUE:mailto:alex@example.org\r\nEND:VEVENT\r\n", f->http->mode == 12 ? "DECLINED" : "ACCEPTED");
  ECalComponent *desired = e_cal_component_new_from_string (ics);
  g_autoptr (GcalConferenceResource) resource = gcal_conference_resource_new ("teams", UUID, gcal_conference_connection_get_subject (connection), gcal_conference_connection_get_issuer (connection), "graph-event-id", "https://teams.microsoft.com/l/meetup-join/fixture", NULL);
  GAsyncResult *pending = NULL;
  gcal_conference_calendar_service_save_async (service, connection, "goa:123", source, desired, before, resource, UUID, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  g_autoptr (GcalConferenceCalendarReceipt) receipt = gcal_conference_calendar_service_save_finish (service, result, &error);
  if (f->http->mode == 12 || f->http->recurrence_kind)
    {
      g_assert_null (receipt);
      int code = f->http->recurrence_kind ? GCAL_CONFERENCE_ERROR_CONFLICT : GCAL_CONFERENCE_ERROR_UNSUPPORTED;
      g_assert_error (error, GCAL_CONFERENCE_ERROR, code);
      g_assert_cmpuint (f->http->writes, ==, 0);
    }
  else
    {
      g_assert_no_error (error);
      g_assert_nonnull (receipt);
      g_assert_cmpuint (f->http->writes, ==, 1);
    }
  /* Immutable caller snapshots retain their notes and attendee response. */
  GSList *notes = e_cal_component_get_descriptions (desired);
  g_assert_cmpstr (e_cal_component_text_get_value (notes->data), ==, "Original notes");
  g_slist_free_full (notes, e_cal_component_text_free);
  g_object_unref (source);
  g_object_unref (before);
  g_object_unref (desired);
}

/* #29 R7: removing the last reminder of an existing Meet event clears it on
 * Google; keeping it sends it as it is. */
static void reminder_update (Fixture *f, gconstpointer data)
{
  if (GPOINTER_TO_INT (data))
    f->http->removed_alarm = TRUE;
  else
    f->http->kept_alarm = TRUE;
  update_event (f, GUINT_TO_POINTER (6));
}
static void metadata_update (Fixture *f, gconstpointer data)
{
  f->http->attendee_metadata = TRUE;
  f->http->edit_attendees = GPOINTER_TO_INT (data) == 1;
  f->http->exported_attendee_parameters = GPOINTER_TO_INT (data) == 2;
  update_event (f, GUINT_TO_POINTER (6));
}
static void recurrence_update (Fixture *f, gconstpointer data)
{
  f->http->recurrence_kind = GPOINTER_TO_UINT (data);
  if (f->http->recurrence_kind < 4) update_event (f, GUINT_TO_POINTER (6));
  else graph_update_responses (f, GUINT_TO_POINTER (11));
}
static void recurrence_delete (Fixture *f, gconstpointer data)
{
  guint kind = GPOINTER_TO_UINT (data);
  gboolean graph = kind >= 4;
  f->http->recurrence_kind = kind;
  f->http->mode = graph ? 11 : 5;
  f->provider = graph ? "ms_graph" : "google";
  const char *provider = graph ? "teams" : "meet";
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_account (f, provider, "goa:123", &error);
  g_assert_no_error (error);
  g_autoptr (GcalConferenceCalendarService) service = gcal_conference_calendar_service_new (provider, f->auth, TRUE);
  g_autoptr (ESource) source = e_source_new_with_uid ("selected", NULL, NULL);
  if (graph)
    {
      g_type_ensure (test_m365_folder_get_type ());
      e_source_backend_set_backend_name (e_source_get_extension (source, E_SOURCE_EXTENSION_CALENDAR), "microsoft365");
      g_object_set (e_source_get_extension (source, "Microsoft365 Folder"), "id", "graph-selected", NULL);
    }
  else e_source_resource_set_identity (e_source_get_extension (source, E_SOURCE_EXTENSION_RESOURCE), "first@example.org");
  g_autoptr (GcalConferenceResource) resource = gcal_conference_resource_new (provider, UUID, gcal_conference_connection_get_subject (connection), gcal_conference_connection_get_issuer (connection), graph ? "graph-event-id" : "exact-id", graph ? "https://teams.microsoft.com/l/meetup-join/fixture" : "https://meet.google.com/abc-defg-hij", NULL);
  GAsyncResult *pending = NULL;
  gcal_conference_calendar_service_remove_async (service, connection, "goa:123", source, resource, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  g_assert_false (gcal_conference_calendar_service_remove_finish (service, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_cmpuint (f->http->writes, ==, 0);
}
static void
series_operation (Fixture *f, gconstpointer data)
{
  guint kind = GPOINTER_TO_UINT (data);
  f->http->series = f->http->server_series = TRUE;
  f->http->change_rule = kind == 2 || kind == 6;
  f->http->expected_conflict = kind >= 4;
  if (kind == 4 || kind == 5) f->http->server_series = FALSE;
  if (kind == 6) f->http->concurrent_rule = TRUE;
  if (kind == 7 || kind == 8) f->http->recurrence_kind = 2;
  if (kind == 9) f->http->recurrence_kind = 3;
  if (kind == 0) create_event (f, NULL);
  else if (kind == 3 || kind == 5 || kind == 8) remove_event (f, NULL);
  else update_event (f, GUINT_TO_POINTER (6));
}

static void
convert_recurrence (Fixture *f, gconstpointer data)
{
  f->http->converting = TRUE;
  guint variant = GPOINTER_TO_UINT (data);
  f->http->series = f->http->server_series = (variant & 256) != 0;
  f->http->converted_series = !f->http->series;
  f->http->conversion_reject = variant & 255;
  if (f->http->conversion_reject == 6) f->http->server_series = !f->http->series;
  update_event (f, GUINT_TO_POINTER (6));
}

static void
reject_invalid_remote_ids (Fixture *f, gconstpointer data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_account (f, "meet", "goa:123", &error);
  g_assert_no_error (error);
  g_autoptr (GcalConferenceCalendarService) service = gcal_conference_calendar_service_new ("meet", f->auth, TRUE);
  g_autoptr (ESource) source = e_source_new_with_uid ("selected", NULL, NULL);
  e_source_resource_set_identity (e_source_get_extension (source, E_SOURCE_EXTENSION_RESOURCE), "first@example.org");
  const char *bad_ids[] = { ".", "..", "a/b", "a?b", "a#b", "a\nb" };
  for (guint i = 0; i < G_N_ELEMENTS (bad_ids); i++)
    {
      g_autoptr (GcalConferenceResource) res = gcal_conference_resource_new ("meet", UUID, gcal_conference_connection_get_subject (connection), gcal_conference_connection_get_issuer (connection), bad_ids[i], "https://meet.google.com/abc-defg-hij", NULL);
      GAsyncResult *pending = NULL;
      gcal_conference_calendar_service_remove_async (service, connection, "goa:123", source, res, NULL, done, &pending);
      g_autoptr (GAsyncResult) result = wait_result (&pending);
      g_assert_false (gcal_conference_calendar_service_remove_finish (service, result, &error));
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
      g_clear_error (&error);
    }
  g_assert_cmpuint (f->http->writes, ==, 0);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add ("/calendar-service/reject-invalid-remote-ids", Fixture, NULL, setup, reject_invalid_remote_ids, teardown);
  g_test_add ("/calendar-service/series-create", Fixture, GUINT_TO_POINTER (0), setup, series_operation, teardown);
  g_test_add ("/calendar-service/series-update", Fixture, GUINT_TO_POINTER (1), setup, series_operation, teardown);
  g_test_add ("/calendar-service/series-rule-update", Fixture, GUINT_TO_POINTER (2), setup, series_operation, teardown);
  g_test_add ("/calendar-service/series-delete", Fixture, GUINT_TO_POINTER (3), setup, series_operation, teardown);
  g_test_add ("/calendar-service/series-update-scope-mismatch", Fixture, GUINT_TO_POINTER (4), setup, series_operation, teardown);
  g_test_add ("/calendar-service/series-delete-scope-mismatch", Fixture, GUINT_TO_POINTER (5), setup, series_operation, teardown);
  g_test_add ("/calendar-service/series-concurrent-rule", Fixture, GUINT_TO_POINTER (6), setup, series_operation, teardown);
  g_test_add ("/calendar-service/series-update-instance-refused", Fixture, GUINT_TO_POINTER (7), setup, series_operation, teardown);
  g_test_add ("/calendar-service/series-delete-instance-refused", Fixture, GUINT_TO_POINTER (8), setup, series_operation, teardown);
  g_test_add ("/calendar-service/series-original-start-refused", Fixture, GUINT_TO_POINTER (9), setup, series_operation, teardown);
  g_test_add ("/calendar-service/create", Fixture, NULL, setup, create_event, teardown);
  g_test_add ("/calendar-service/delegated-refused", Fixture, GUINT_TO_POINTER (2), setup, create_event, teardown);
  g_test_add ("/calendar-service/malformed-result-unknown", Fixture, GUINT_TO_POINTER (3), setup, create_event, teardown);
  g_test_add ("/calendar-service/server-error-unknown", Fixture, GUINT_TO_POINTER (4), setup, create_event, teardown);
  g_test_add ("/calendar-service/delete-exact-event", Fixture, NULL, setup, remove_event, teardown);
  g_test_add ("/calendar-service/graph-create", Fixture, NULL, setup, graph_create, teardown);
  g_test_add ("/calendar-service/update-same-event", Fixture, GUINT_TO_POINTER (6), setup, update_event, teardown);
  g_test_add ("/calendar-service/update-removes-last-reminder", Fixture, GINT_TO_POINTER (TRUE), setup, reminder_update, teardown);
  g_test_add ("/calendar-service/update-keeps-reminder", Fixture, GINT_TO_POINTER (FALSE), setup, reminder_update, teardown);
  g_test_add ("/calendar-service/stale-update-refused", Fixture, GUINT_TO_POINTER (7), setup, update_event, teardown);
  g_test_add ("/calendar-service/google-collision-reconcile", Fixture, GUINT_TO_POINTER (8), setup, create_event, teardown);
  g_test_add ("/calendar-service/google-pending-poll", Fixture, GUINT_TO_POINTER (9), setup, create_event, teardown);
  g_test_add ("/calendar-service/graph-accepted-update", Fixture, GUINT_TO_POINTER (11), setup, graph_update_responses, teardown);
  g_test_add ("/calendar-service/graph-response-change-refused", Fixture, GUINT_TO_POINTER (12), setup, graph_update_responses, teardown);
  g_test_add ("/calendar-service/google-unchanged-attendee-metadata", Fixture, NULL, setup, metadata_update, teardown);
  g_test_add ("/calendar-service/google-edited-attendee-metadata", Fixture, GINT_TO_POINTER (1), setup, metadata_update, teardown);
  g_test_add ("/calendar-service/google-exported-attendee-title-edit", Fixture, GINT_TO_POINTER (2), setup, metadata_update, teardown);
  for (guint kind = 1; kind <= 6; kind++)
    {
      g_autofree char *update = g_strdup_printf ("/calendar-service/recurring-update-refused/%u", kind);
      g_autofree char *remove = g_strdup_printf ("/calendar-service/recurring-delete-refused/%u", kind);
      g_test_add (update, Fixture, GUINT_TO_POINTER (kind), setup, recurrence_update, teardown);
      g_test_add (remove, Fixture, GUINT_TO_POINTER (kind), setup, recurrence_delete, teardown);
    }
  g_test_add ("/calendar-service/oneoff-to-weekly", Fixture, NULL, setup, convert_recurrence, teardown);
  g_test_add ("/calendar-service/master-to-never", Fixture, GUINT_TO_POINTER (256), setup, convert_recurrence, teardown);
  for (guint kind = 1; kind <= 7; kind++)
    for (guint remove = 0; remove <= 1; remove++)
      {
        g_autofree char *path = g_strdup_printf ("/calendar-service/conversion-reject/%u/%u", remove, kind);
        g_test_add (path, Fixture, GUINT_TO_POINTER (kind | (remove ? 256 : 0)), setup, convert_recurrence, teardown);
      }
  return g_test_run ();
}
