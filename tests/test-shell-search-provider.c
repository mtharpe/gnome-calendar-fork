/* test-shell-search-provider.c
 *
 * Activating a Shell search result must locate the event it names. The
 * activation handler used to shadow its outer `event` pointer and abort on
 * g_assert (GCAL_IS_EVENT (event)).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "config.h"

#include "gcal-application.h"
#include "gcal-calendar-monitor.h"
#include "gcal-event.h"
#include "gcal-manager.h"
#include "gcal-shell-search-provider.h"
#include "gcal-stub-calendar.h"
#include "gcal-timeline.h"
#include "gcal-timeline-subscriber.h"

#include <string.h>

#include "libecal/libecal.h"
#include <libedataserver/libedataserver.h>

G_DEFINE_AUTOPTR_CLEANUP_FUNC (ECalComponent, g_object_unref)

#define PROVIDER_PATH SEARCH_PROVIDER_OBJECT_PATH
#define PROVIDER_INTERFACE "org.gnome.Shell.SearchProvider2"

#define STUB_EVENT "BEGIN:VEVENT\n"             \
                   "SUMMARY:Doctor Visit\n"     \
                   "UID:single@uid\n"           \
                   "DTSTAMP:19970114T170000Z\n" \
                   "DTSTART:20180716T170000Z\n" \
                   "DTEND:20180716T180000Z\n"   \
                   "END:VEVENT\n"

GDBusProxy *__real_g_dbus_proxy_new_for_bus_sync (GBusType, GDBusProxyFlags, GDBusInterfaceInfo *, const char *, const char *, const char *, GCancellable *, GError **);
GDBusProxy *
__wrap_g_dbus_proxy_new_for_bus_sync (GBusType bus, GDBusProxyFlags flags, GDBusInterfaceInfo *info,
                                      const char *name, const char *path, const char *interface,
                                      GCancellable *cancel, GError **error)
{
  return __real_g_dbus_proxy_new_for_bus_sync (bus, flags | G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
                                               info, name, path, interface, cancel, error);
}

void __real_g_dbus_proxy_new_for_bus (GBusType, GDBusProxyFlags, GDBusInterfaceInfo *, const char *, const char *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
void
__wrap_g_dbus_proxy_new_for_bus (GBusType bus, GDBusProxyFlags flags, GDBusInterfaceInfo *info,
                                 const char *name, const char *path, const char *interface,
                                 GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  if (bus == G_BUS_TYPE_SYSTEM)
    bus = G_BUS_TYPE_SESSION;
  __real_g_dbus_proxy_new_for_bus (bus, flags | G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
                                   info, name, path, interface, cancel, callback, data);
}

/* The provider connects to its manager in constructed(); the test does not
 * start the context, so supply a real manager instead of NULL. */
static GcalManager *test_manager;

GcalManager *__real_gcal_context_get_manager (GcalContext *context);
GcalManager *
__wrap_gcal_context_get_manager (GcalContext *context)
{
  if (!test_manager)
    test_manager = gcal_manager_new ();

  return test_manager;
}

static gboolean activation_requested;

void __real_g_application_activate (GApplication *application);
void
__wrap_g_application_activate (GApplication *application)
{
  activation_requested = TRUE;
}

/* What activation asks the application to select when it opens. */
static gchar *selected_uuid;
static gboolean initial_date_set;

void __real_gcal_application_set_uuid (GcalApplication *self, const gchar *uuid);
void
__wrap_gcal_application_set_uuid (GcalApplication *self,
                                  const gchar     *uuid)
{
  g_free (selected_uuid);
  selected_uuid = g_strdup (uuid);
  __real_gcal_application_set_uuid (self, uuid);
}

void __real_gcal_application_set_initial_date (GcalApplication *self, GDateTime *date);
void
__wrap_gcal_application_set_initial_date (GcalApplication *self,
                                          GDateTime       *date)
{
  initial_date_set = date != NULL;
  __real_gcal_application_set_initial_date (self, date);
}

static void
on_call_done (GObject      *source,
              GAsyncResult *result,
              gpointer      data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) reply = NULL;
  gboolean *done = data;

  /* The handler must answer the call, and successfully. */
  reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (reply);
  *done = TRUE;
}

static GcalEvent *
create_event (void)
{
  g_autoptr (ECalComponent) component = NULL;
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autoptr (GError) error = NULL;
  GcalEvent *event;

  component = e_cal_component_new_from_string (STUB_EVENT);
  g_assert_nonnull (component);

  calendar = gcal_stub_calendar_new (NULL, &error);
  g_assert_no_error (error);

  event = gcal_event_new (calendar, component, &error);
  g_assert_no_error (error);
  g_assert_nonnull (event);

  return event;
}

static void
run_activation (void)
{
  g_autoptr (GDBusConnection) connection = NULL;
  g_autoptr (GcalShellSearchProvider) provider = NULL;
  g_autoptr (GListStore) store = NULL;
  g_autoptr (GcalEvent) event = NULL;
  g_autoptr (GError) error = NULL;
  GcalTimelineSubscriberInterface *iface;
  const gchar *terms[] = { "doctor", NULL };
  const gchar *uid;
  gboolean done = FALSE;
  gint64 deadline;

  provider = gcal_shell_search_provider_new ();
  g_assert_nonnull (provider);

  event = create_event ();
  uid = gcal_event_get_uid (event);
  g_assert_nonnull (uid);

  store = g_list_store_new (GCAL_TYPE_EVENT);
  g_list_store_append (store, event);

  iface = GCAL_TIMELINE_SUBSCRIBER_GET_IFACE (provider);
  g_assert_nonnull (iface->set_model);
  iface->set_model (GCAL_TIMELINE_SUBSCRIBER (provider), G_LIST_MODEL (store));

  connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  g_assert_no_error (error);
  g_assert_nonnull (connection);

  g_assert_true (gcal_shell_search_provider_dbus_export (provider, connection, PROVIDER_PATH, &error));
  g_assert_no_error (error);

  g_dbus_connection_call (connection,
                          g_dbus_connection_get_unique_name (connection),
                          PROVIDER_PATH,
                          PROVIDER_INTERFACE,
                          "ActivateResult",
                          g_variant_new ("(s^asu)", uid, terms, (guint32) 0),
                          NULL,
                          G_DBUS_CALL_FLAGS_NONE,
                          -1,
                          NULL,
                          on_call_done,
                          &done);

  /* R5: wait for the reply, not only for the application activation. */
  deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!done && g_get_monotonic_time () < deadline)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }

  g_assert_true (activation_requested);
  g_assert_true (done);

  gcal_shell_search_provider_dbus_unexport (provider, connection, PROVIDER_PATH);
}

static void
run_stale_activation (void)
{
  g_autoptr (GDBusConnection) connection = NULL;
  g_autoptr (GcalShellSearchProvider) provider = NULL;
  g_autoptr (GListStore) store = NULL;
  g_autoptr (GcalEvent) event = NULL;
  g_autoptr (GError) error = NULL;
  GcalTimelineSubscriberInterface *iface;
  const gchar *terms[] = { "doctor", NULL };
  gboolean done = FALSE;
  gint64 deadline;

  provider = gcal_shell_search_provider_new ();
  event = create_event ();

  /* The search found the event; it went away before the user clicked it.
   * Another event is still there and must not be picked instead. */
  store = g_list_store_new (GCAL_TYPE_EVENT);
  g_list_store_append (store, event);
  iface = GCAL_TIMELINE_SUBSCRIBER_GET_IFACE (provider);
  iface->set_model (GCAL_TIMELINE_SUBSCRIBER (provider), G_LIST_MODEL (store));

  connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  g_assert_no_error (error);
  g_assert_true (gcal_shell_search_provider_dbus_export (provider, connection, PROVIDER_PATH, &error));
  g_assert_no_error (error);

  /* Left over from an earlier activation. */
  activation_requested = FALSE;
  selected_uuid = g_strdup ("stub:earlier@uid");
  initial_date_set = TRUE;
  g_dbus_connection_call (connection,
                          g_dbus_connection_get_unique_name (connection),
                          PROVIDER_PATH,
                          PROVIDER_INTERFACE,
                          "ActivateResult",
                          g_variant_new ("(s^asu)", "stub:removed@uid", terms, (guint32) 0),
                          NULL,
                          G_DBUS_CALL_FLAGS_NONE,
                          -1,
                          NULL,
                          on_call_done,
                          &done);

  deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!done && g_get_monotonic_time () < deadline)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }

  /* Calendar opens with no event selected and on no stale date, and the
   * call is answered. */
  g_assert_true (done);
  g_assert_true (activation_requested);
  g_assert_null (selected_uuid);
  g_assert_false (initial_date_set);

  gcal_shell_search_provider_dbus_unexport (provider, connection, PROVIDER_PATH);
}

/* R3: activating a result whose event went away asserted (development) or
 * crashed (release). */
static void
activate_stale_result_opens_calendar (void)
{
  if (g_test_subprocess ())
    {
      run_stale_activation ();
      return;
    }

  g_test_trap_subprocess (NULL, 15 * G_TIME_SPAN_SECOND, G_TEST_SUBPROCESS_DEFAULT);
  g_test_trap_assert_passed ();
}

static void
run_launch_search (void)
{
  g_autoptr (GDBusConnection) connection = NULL;
  g_autoptr (GcalShellSearchProvider) provider = NULL;
  g_autoptr (GError) error = NULL;
  const gchar *terms[] = { "doctor", "visit", NULL };
  gboolean done = FALSE;
  gint64 deadline;

  provider = gcal_shell_search_provider_new ();
  connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  g_assert_no_error (error);
  g_assert_true (gcal_shell_search_provider_dbus_export (provider, connection, PROVIDER_PATH, &error));
  g_assert_no_error (error);

  activation_requested = FALSE;
  g_dbus_connection_call (connection,
                          g_dbus_connection_get_unique_name (connection),
                          PROVIDER_PATH,
                          PROVIDER_INTERFACE,
                          "LaunchSearch",
                          g_variant_new ("(^asu)", terms, (guint32) 0),
                          NULL,
                          G_DBUS_CALL_FLAGS_NONE,
                          -1,
                          NULL,
                          on_call_done,
                          &done);

  deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!done && g_get_monotonic_time () < deadline)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }

  g_assert_true (activation_requested);
  g_assert_true (done);

  gcal_shell_search_provider_dbus_unexport (provider, connection, PROVIDER_PATH);
}

/* R5: LaunchSearch opens Calendar and answers the call. */
static void
launch_search_completes (void)
{
  if (g_test_subprocess ())
    {
      run_launch_search ();
      return;
    }

  g_test_trap_subprocess (NULL, 15 * G_TIME_SPAN_SECOND, G_TEST_SUBPROCESS_DEFAULT);
  g_test_trap_assert_passed ();
}

static void
activate_result_finds_the_event (void)
{
  if (g_test_subprocess ())
    {
      run_activation ();
      return;
    }

  /* The unfixed handler aborts on g_assert (GCAL_IS_EVENT (event)); run the
   * activation in a child so the parent reports that abort as a test failure
   * instead of dying with it. */
  g_test_trap_subprocess (NULL, 15 * G_TIME_SPAN_SECOND, G_TEST_SUBPROCESS_DEFAULT);
  g_test_trap_assert_passed ();
}

gboolean __real_gcal_calendar_monitor_is_complete (GcalCalendarMonitor *monitor);
gboolean
__wrap_gcal_calendar_monitor_is_complete (GcalCalendarMonitor *monitor)
{
  return TRUE;
}

/* The stub calendar has no EDS client. Keep its monitor from starting a view;
 * update_completed_calendars() then treats the timeline as vacuously complete. */
gboolean __real_gcal_calendar_get_visible (GcalCalendar *calendar);
gboolean
__wrap_gcal_calendar_get_visible (GcalCalendar *calendar)
{
  return FALSE;
}

static gboolean search_reply_received;
static gboolean search_reply_ok;

/* GetResultMetas must release the GDateTime it creates per result. */
static gboolean capture_local_datetime;
static GDateTime *metas_local_datetime;
static guint metas_local_datetime_unrefs;

GDateTime *__real_g_date_time_to_local (GDateTime *datetime);
GDateTime *
__wrap_g_date_time_to_local (GDateTime *datetime)
{
  GDateTime *local = __real_g_date_time_to_local (datetime);

  if (capture_local_datetime)
    metas_local_datetime = local;

  return local;
}

void __real_g_date_time_unref (GDateTime *datetime);
void
__wrap_g_date_time_unref (GDateTime *datetime)
{
  if (datetime == metas_local_datetime)
    metas_local_datetime_unrefs++;

  __real_g_date_time_unref (datetime);
}

/* The query the provider hands its timeline for the last search. */
static gchar *last_filter;

static gboolean wait_for_filter_containing (const gchar *needle);

static void
on_search_reply (GObject      *source,
                 GAsyncResult *result,
                 gpointer      data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) reply = NULL;

  reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
  search_reply_ok = reply != NULL;
  search_reply_received = TRUE;
}

static void
run_subscribed_search (void)
{
  g_autoptr (GDBusConnection) connection = NULL;
  g_autoptr (GcalShellSearchProvider) provider = NULL;
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autoptr (GError) error = NULL;
  const gchar *terms[] = { "doctor", NULL };
  gint64 deadline;

  provider = gcal_shell_search_provider_new ();
  g_assert_nonnull (provider);

  connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  g_assert_no_error (error);
  g_assert_nonnull (connection);

  g_assert_true (gcal_shell_search_provider_dbus_export (provider, connection, PROVIDER_PATH, &error));
  g_assert_no_error (error);

  g_clear_pointer (&last_filter, g_free);
  g_dbus_connection_call (connection,
                          g_dbus_connection_get_unique_name (connection),
                          PROVIDER_PATH,
                          PROVIDER_INTERFACE,
                          "GetInitialResultSet",
                          g_variant_new ("(^as)", terms),
                          NULL,
                          G_DBUS_CALL_FLAGS_NONE,
                          -1,
                          NULL,
                          on_search_reply,
                          NULL);

  /* Let the pending search reach the provider before the timeline completes. */
  g_assert_true (wait_for_filter_containing ("doctor"));

  /* Adding the first calendar makes the timeline complete; a subscribed
   * provider then answers the pending search. */
  calendar = gcal_stub_calendar_new (NULL, &error);
  g_assert_no_error (error);
  g_signal_emit_by_name (test_manager, "calendar-added", calendar);

  deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!search_reply_received && g_get_monotonic_time () < deadline)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }

  g_assert_true (search_reply_received);
  g_assert_true (search_reply_ok);

  gcal_shell_search_provider_dbus_unexport (provider, connection, PROVIDER_PATH);
}

void __real_gcal_timeline_set_filter (GcalTimeline *timeline, const gchar *filter);
void
__wrap_gcal_timeline_set_filter (GcalTimeline *timeline,
                                 const gchar  *filter)
{
  g_free (last_filter);
  last_filter = g_strdup (filter);
  __real_gcal_timeline_set_filter (timeline, filter);
}

static void
run_multi_term_search (void)
{
  g_autoptr (GDBusConnection) connection = NULL;
  g_autoptr (GcalShellSearchProvider) provider = NULL;
  g_autoptr (GError) error = NULL;
  const gchar *terms[] = { "doctor", "budget", "review", NULL };
  gint64 deadline;

  provider = gcal_shell_search_provider_new ();
  connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  g_assert_no_error (error);
  g_assert_true (gcal_shell_search_provider_dbus_export (provider, connection, PROVIDER_PATH, &error));
  g_assert_no_error (error);

  g_clear_pointer (&last_filter, g_free);
  g_dbus_connection_call (connection,
                          g_dbus_connection_get_unique_name (connection),
                          PROVIDER_PATH,
                          PROVIDER_INTERFACE,
                          "GetInitialResultSet",
                          g_variant_new ("(^as)", terms),
                          NULL,
                          G_DBUS_CALL_FLAGS_NONE,
                          -1,
                          NULL,
                          NULL,
                          NULL);

  deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!last_filter && g_get_monotonic_time () < deadline)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }

  /* Every word narrows the search: the filter requires each of them. */
  g_assert_nonnull (last_filter);
  g_test_message ("filter: %s", last_filter);
  for (guint i = 0; terms[i]; i++)
    {
      g_autofree gchar *summary = g_strdup_printf ("(contains? \"summary\" \"%s\")", terms[i]);
      g_autofree gchar *description = g_strdup_printf ("(contains? \"description\" \"%s\")", terms[i]);

      g_assert_nonnull (strstr (last_filter, summary));
      g_assert_nonnull (strstr (last_filter, description));
    }
  g_assert_true (g_str_has_prefix (last_filter, "(and (and "));

  gcal_shell_search_provider_dbus_unexport (provider, connection, PROVIDER_PATH);
}

/* R18: the search loop used terms[0] for every word, so later words never
 * narrowed the results. */
static void
search_uses_every_term (void)
{
  if (g_test_subprocess ())
    {
      run_multi_term_search ();
      return;
    }

  g_test_trap_subprocess (NULL, 15 * G_TIME_SPAN_SECOND, G_TEST_SUBPROCESS_DEFAULT);
  g_test_trap_assert_passed ();
}

/* Wait for @flag, iterating the main context; the bound only catches a hang. */
static gboolean
wait_for_flag (const gboolean *flag)
{
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;

  while (!*flag && g_get_monotonic_time () < deadline)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }

  return *flag;
}

static gboolean
wait_for_filter_containing (const gchar *needle)
{
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;

  while (!(last_filter && strstr (last_filter, needle)) && g_get_monotonic_time () < deadline)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }

  return last_filter && strstr (last_filter, needle);
}

/* A stub contains? that records the text it is asked to match. Summary
 * matches fail and description matches succeed, so neither (or ...) nor
 * (and ...) can skip a clause: every one is recorded. */
static ESExpResult *
record_contains (ESExp        *sexp,
                 gint          argc,
                 ESExpResult **argv,
                 gpointer      data)
{
  GPtrArray *recorded = data;
  ESExpResult *result;

  g_assert_cmpint (argc, ==, 2);
  g_assert_cmpint (argv[0]->type, ==, ESEXP_RES_STRING);
  g_assert_cmpint (argv[1]->type, ==, ESEXP_RES_STRING);
  g_ptr_array_add (recorded, g_strdup_printf ("%s=%s", argv[0]->value.string, argv[1]->value.string));

  result = e_sexp_result_new (sexp, ESEXP_RES_BOOL);
  result->value.boolean = g_str_equal (argv[0]->value.string, "description");
  return result;
}

/* Parse @query as EDS does and return what each contains? was asked for. */
static GPtrArray *
evaluate_query (const gchar *query)
{
  g_autoptr (ESExp) sexp = e_sexp_new ();
  GPtrArray *recorded = g_ptr_array_new_with_free_func (g_free);
  ESExpResult *result;

  e_sexp_add_function (sexp, 0, "contains?", record_contains, recorded);
  e_sexp_input_text (sexp, query, strlen (query));
  g_assert_cmpint (e_sexp_parse (sexp), ==, 0);

  result = e_sexp_eval (sexp);
  g_assert_nonnull (result);
  e_sexp_result_free (sexp, result);

  return recorded;
}

static void
run_escaped_search (void)
{
  g_autoptr (GDBusConnection) connection = NULL;
  g_autoptr (GcalShellSearchProvider) provider = NULL;
  g_autoptr (GPtrArray) recorded = NULL;
  g_autoptr (GError) error = NULL;
  const gchar *terms[] = { "a\"b", "back\\slash", "it's", NULL };
  gboolean filtered;
  guint n = 0;

  provider = gcal_shell_search_provider_new ();
  connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  g_assert_no_error (error);
  g_assert_true (gcal_shell_search_provider_dbus_export (provider, connection, PROVIDER_PATH, &error));
  g_assert_no_error (error);

  g_clear_pointer (&last_filter, g_free);
  g_dbus_connection_call (connection,
                          g_dbus_connection_get_unique_name (connection),
                          PROVIDER_PATH,
                          PROVIDER_INTERFACE,
                          "GetInitialResultSet",
                          g_variant_new ("(^as)", terms),
                          NULL,
                          G_DBUS_CALL_FLAGS_NONE,
                          -1,
                          NULL,
                          NULL,
                          NULL);

  filtered = wait_for_filter_containing ("contains?");
  g_assert_true (filtered);
  g_test_message ("filter: %s", last_filter);

  /* The query is well formed and asks for exactly what the user typed. */
  recorded = evaluate_query (last_filter);
  for (guint i = 0; terms[i]; i++)
    {
      g_autofree gchar *summary = g_strdup_printf ("summary=%s", terms[i]);
      g_autofree gchar *description = g_strdup_printf ("description=%s", terms[i]);

      g_assert_true (g_ptr_array_find_with_equal_func (recorded, summary, g_str_equal, NULL));
      g_assert_true (g_ptr_array_find_with_equal_func (recorded, description, g_str_equal, NULL));
      n += 2;
    }
  g_assert_cmpuint (recorded->len, ==, n);

  gcal_shell_search_provider_dbus_unexport (provider, connection, PROVIDER_PATH);
}

/* A term with a quote made the EDS query invalid, so the search never
 * completed and the Shell call was never answered. */
static void
search_escapes_quotes (void)
{
  if (g_test_subprocess ())
    {
      run_escaped_search ();
      return;
    }

  g_test_trap_subprocess (NULL, 15 * G_TIME_SPAN_SECOND, G_TEST_SUBPROCESS_DEFAULT);
  g_test_trap_assert_passed ();
}

typedef struct
{
  gboolean received;
  gboolean ok;
  gsize n_results;
} SearchReply;

static void
on_recorded_search_reply (GObject      *source,
                          GAsyncResult *result,
                          gpointer      data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) reply = NULL;
  SearchReply *search_reply = data;

  reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
  search_reply->ok = reply != NULL && g_variant_is_of_type (reply, G_VARIANT_TYPE ("(as)"));
  if (search_reply->ok)
    {
      g_autoptr (GVariant) results = g_variant_get_child_value (reply, 0);

      search_reply->n_results = g_variant_n_children (results);
    }
  search_reply->received = TRUE;
}

static void
send_search (GDBusConnection *connection,
             const gchar     *method,
             const gchar    **terms,
             SearchReply     *reply)
{
  GVariant *parameters;

  if (g_str_equal (method, "GetSubsearchResultSet"))
    parameters = g_variant_new ("(^as^as)", (const gchar *[]) { NULL }, terms);
  else
    parameters = g_variant_new ("(^as)", terms);

  g_dbus_connection_call (connection,
                          g_dbus_connection_get_unique_name (connection),
                          PROVIDER_PATH,
                          PROVIDER_INTERFACE,
                          method,
                          parameters,
                          NULL,
                          G_DBUS_CALL_FLAGS_NONE,
                          -1,
                          NULL,
                          on_recorded_search_reply,
                          reply);
}

static void
run_superseded_search (void)
{
  g_autoptr (GDBusConnection) connection = NULL;
  g_autoptr (GcalShellSearchProvider) provider = NULL;
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autoptr (GError) error = NULL;
  const gchar *first_terms[] = { "doctor", NULL };
  const gchar *second_terms[] = { "budget", NULL };
  SearchReply first = { 0, }, second = { 0, };

  provider = gcal_shell_search_provider_new ();
  connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  g_assert_no_error (error);
  g_assert_true (gcal_shell_search_provider_dbus_export (provider, connection, PROVIDER_PATH, &error));
  g_assert_no_error (error);

  /* No calendar has been added: the timeline stays incomplete, so each
   * search stays pending until the test completes it. */
  g_clear_pointer (&last_filter, g_free);
  send_search (connection, "GetInitialResultSet", first_terms, &first);
  g_assert_true (wait_for_filter_containing ("doctor"));

  /* The user types on: a subsearch replaces the pending search. */
  send_search (connection, "GetSubsearchResultSet", second_terms, &second);
  g_assert_true (wait_for_filter_containing ("budget"));

  /* The earlier call is answered, empty; the newer one is still pending. */
  g_assert_true (wait_for_flag (&first.received));
  g_assert_true (first.ok);
  g_assert_cmpuint (first.n_results, ==, 0);
  g_assert_false (second.received);

  /* Adding the first calendar completes the timeline, which answers the
   * newer search. */
  calendar = gcal_stub_calendar_new (NULL, &error);
  g_assert_no_error (error);
  g_signal_emit_by_name (test_manager, "calendar-added", calendar);

  g_assert_true (wait_for_flag (&second.received));
  g_assert_true (second.ok);

  gcal_shell_search_provider_dbus_unexport (provider, connection, PROVIDER_PATH);
}

/* A search replaced by a newer one was dropped without an answer, so the
 * Shell's earlier call waited for its own D-Bus timeout. */
static void
superseded_search_is_answered (void)
{
  if (g_test_subprocess ())
    {
      run_superseded_search ();
      return;
    }

  g_test_trap_subprocess (NULL, 15 * G_TIME_SPAN_SECOND, G_TEST_SUBPROCESS_DEFAULT);
  g_test_trap_assert_passed ();
}

static void
run_empty_search (void)
{
  g_autoptr (GDBusConnection) connection = NULL;
  g_autoptr (GcalShellSearchProvider) provider = NULL;
  g_autoptr (GError) error = NULL;
  const gchar *terms[] = { NULL };
  SearchReply reply = { 0, };

  provider = gcal_shell_search_provider_new ();
  connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  g_assert_no_error (error);
  g_assert_true (gcal_shell_search_provider_dbus_export (provider, connection, PROVIDER_PATH, &error));
  g_assert_no_error (error);

  /* Nothing to search for: answered at once, empty, with no search started. */
  g_clear_pointer (&last_filter, g_free);
  send_search (connection, "GetInitialResultSet", terms, &reply);
  g_assert_true (wait_for_flag (&reply.received));
  g_assert_true (reply.ok);
  g_assert_cmpuint (reply.n_results, ==, 0);
  g_assert_null (last_filter);

  gcal_shell_search_provider_dbus_unexport (provider, connection, PROVIDER_PATH);
}

/* Any D-Bus caller can send no terms; the provider searched for terms[0]. */
static void
empty_search_is_answered (void)
{
  if (g_test_subprocess ())
    {
      run_empty_search ();
      return;
    }

  g_test_trap_subprocess (NULL, 15 * G_TIME_SPAN_SECOND, G_TEST_SUBPROCESS_DEFAULT);
  g_test_trap_assert_passed ();
}

static gboolean metas_reply_received;

static void
on_metas_reply (GObject      *source,
                GAsyncResult *result,
                gpointer      data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) reply = NULL;

  reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
  g_assert_no_error (error);
  metas_reply_received = reply != NULL;
}

static void
get_result_metas_releases_the_local_datetime (void)
{
  g_autoptr (GDBusConnection) connection = NULL;
  g_autoptr (GcalShellSearchProvider) provider = NULL;
  g_autoptr (GListStore) store = NULL;
  g_autoptr (GcalEvent) event = NULL;
  g_autoptr (GError) error = NULL;
  GcalTimelineSubscriberInterface *iface;
  const gchar *results[2];
  gint64 deadline;

  provider = gcal_shell_search_provider_new ();
  g_assert_nonnull (provider);

  event = create_event ();
  results[0] = gcal_event_get_uid (event);
  results[1] = NULL;

  store = g_list_store_new (GCAL_TYPE_EVENT);
  g_list_store_append (store, event);

  iface = GCAL_TIMELINE_SUBSCRIBER_GET_IFACE (provider);
  iface->set_model (GCAL_TIMELINE_SUBSCRIBER (provider), G_LIST_MODEL (store));

  connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  g_assert_no_error (error);
  g_assert_nonnull (connection);

  g_assert_true (gcal_shell_search_provider_dbus_export (provider, connection, PROVIDER_PATH, &error));
  g_assert_no_error (error);

  metas_local_datetime = NULL;
  metas_local_datetime_unrefs = 0;
  capture_local_datetime = TRUE;
  g_dbus_connection_call (connection,
                          g_dbus_connection_get_unique_name (connection),
                          PROVIDER_PATH,
                          PROVIDER_INTERFACE,
                          "GetResultMetas",
                          g_variant_new ("(^as)", results),
                          NULL,
                          G_DBUS_CALL_FLAGS_NONE,
                          -1,
                          NULL,
                          on_metas_reply,
                          NULL);

  deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!metas_reply_received && g_get_monotonic_time () < deadline)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
  capture_local_datetime = FALSE;

  g_assert_true (metas_reply_received);
  g_assert_nonnull (metas_local_datetime);
  g_assert_cmpuint (metas_local_datetime_unrefs, ==, 1);

  gcal_shell_search_provider_dbus_unexport (provider, connection, PROVIDER_PATH);
}

static GVariant *stale_metas_reply;
static gboolean stale_metas_done;

static void
on_stale_metas_reply (GObject      *source,
                      GAsyncResult *result,
                      gpointer      data)
{
  g_autoptr (GError) error = NULL;

  stale_metas_reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
  g_assert_no_error (error);
  stale_metas_done = TRUE;
}

static void
run_stale_metas (void)
{
  g_autoptr (GDBusConnection) connection = NULL;
  g_autoptr (GcalShellSearchProvider) provider = NULL;
  g_autoptr (GListStore) store = NULL;
  g_autoptr (GcalEvent) event = NULL;
  g_autoptr (GVariant) metas = NULL;
  g_autoptr (GVariant) first = NULL;
  g_autoptr (GError) error = NULL;
  GcalTimelineSubscriberInterface *iface;
  const gchar *results[3];
  const gchar *id = NULL;
  gint64 deadline;

  provider = gcal_shell_search_provider_new ();
  event = create_event ();

  /* The Shell asks for a result it got before the event went away, next to
   * one that is still there. */
  results[0] = "stub:removed@uid";
  results[1] = gcal_event_get_uid (event);
  results[2] = NULL;
  store = g_list_store_new (GCAL_TYPE_EVENT);
  g_list_store_append (store, event);
  iface = GCAL_TIMELINE_SUBSCRIBER_GET_IFACE (provider);
  iface->set_model (GCAL_TIMELINE_SUBSCRIBER (provider), G_LIST_MODEL (store));

  connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  g_assert_no_error (error);
  g_assert_true (gcal_shell_search_provider_dbus_export (provider, connection, PROVIDER_PATH, &error));
  g_assert_no_error (error);

  g_dbus_connection_call (connection,
                          g_dbus_connection_get_unique_name (connection),
                          PROVIDER_PATH,
                          PROVIDER_INTERFACE,
                          "GetResultMetas",
                          g_variant_new ("(^as)", results),
                          G_VARIANT_TYPE ("(aa{sv})"),
                          G_DBUS_CALL_FLAGS_NONE,
                          -1,
                          NULL,
                          on_stale_metas_reply,
                          NULL);

  deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!stale_metas_done && g_get_monotonic_time () < deadline)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }

  /* The stale result is left out; the live one is described without trailing ". ". */
  g_assert_true (stale_metas_done);
  metas = g_variant_get_child_value (stale_metas_reply, 0);
  g_assert_cmpuint (g_variant_n_children (metas), ==, 1);
  first = g_variant_get_child_value (metas, 0);
  g_assert_true (g_variant_lookup (first, "id", "&s", &id));
  g_assert_cmpstr (id, ==, results[1]);
  const gchar *description = NULL;
  g_assert_true (g_variant_lookup (first, "description", "&s", &description));
  g_assert_false (g_str_has_suffix (description, ". "));
  g_clear_pointer (&stale_metas_reply, g_variant_unref);

  gcal_shell_search_provider_dbus_unexport (provider, connection, PROVIDER_PATH);
}

/* R4: GetResultMetas used the NULL event of a stale ID and crashed. */
static void
get_result_metas_skips_stale_ids (void)
{
  if (g_test_subprocess ())
    {
      run_stale_metas ();
      return;
    }

  g_test_trap_subprocess (NULL, 15 * G_TIME_SPAN_SECOND, G_TEST_SUBPROCESS_DEFAULT);
  g_test_trap_assert_passed ();
}

static gboolean pending_reply_received;
static gboolean pending_reply_ok;

static void
on_pending_reply (GObject      *source,
                  GAsyncResult *result,
                  gpointer      data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) reply = NULL;

  reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
  pending_reply_ok = reply != NULL && g_variant_is_of_type (reply, G_VARIANT_TYPE ("(as)"));
  pending_reply_received = TRUE;
}

static void
run_provider_lifetime (void)
{
  g_autoptr (GDBusConnection) connection = NULL;
  g_autoptr (GError) error = NULL;
  GcalShellSearchProvider *provider;
  const gchar *terms[] = { "doctor", NULL };
  gpointer weak;
  gint64 deadline;

  /* Never exported: the caller's reference is the last one. */
  provider = gcal_shell_search_provider_new ();
  weak = provider;
  g_object_add_weak_pointer (G_OBJECT (provider), &weak);
  g_object_unref (provider);
  g_assert_null (weak);

  /* Exported, searched (the search stays pending: no calendar completes the
   * timeline), unexported and released, as the application does. */
  connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  g_assert_no_error (error);
  provider = gcal_shell_search_provider_new ();
  weak = provider;
  g_object_add_weak_pointer (G_OBJECT (provider), &weak);
  g_assert_true (gcal_shell_search_provider_dbus_export (provider, connection, PROVIDER_PATH, &error));
  g_assert_no_error (error);

  g_clear_pointer (&last_filter, g_free);
  g_dbus_connection_call (connection,
                          g_dbus_connection_get_unique_name (connection),
                          PROVIDER_PATH,
                          PROVIDER_INTERFACE,
                          "GetInitialResultSet",
                          g_variant_new ("(^as)", terms),
                          NULL,
                          G_DBUS_CALL_FLAGS_NONE,
                          -1,
                          NULL,
                          on_pending_reply,
                          NULL);
  g_assert_true (wait_for_filter_containing ("doctor"));
  g_assert_false (pending_reply_received);

  gcal_shell_search_provider_dbus_unexport (provider, connection, PROVIDER_PATH);
  g_object_unref (provider);
  g_assert_null (weak);

  /* The pending search is answered, empty, rather than left hanging. */
  deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!pending_reply_received && g_get_monotonic_time () < deadline)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
  g_assert_true (pending_reply_received);
  g_assert_true (pending_reply_ok);
}

/* R19: the timeline held a reference back to its provider, so no provider
 * was ever finalized. */
static void
provider_is_finalized (void)
{
  if (g_test_subprocess ())
    {
      run_provider_lifetime ();
      return;
    }

  g_test_trap_subprocess (NULL, 15 * G_TIME_SPAN_SECOND, G_TEST_SUBPROCESS_DEFAULT);
  g_test_trap_assert_passed ();
}

static void
provider_is_subscribed_to_its_timeline (void)
{
  if (g_test_subprocess ())
    {
      run_subscribed_search ();
      return;
    }

  /* Before the fix the provider has no model, so timeline completion aborts
   * on g_assert (G_IS_LIST_MODEL (self->events)). Run it in a child. */
  g_test_trap_subprocess (NULL, 15 * G_TIME_SPAN_SECOND, G_TEST_SUBPROCESS_DEFAULT);
  g_test_trap_assert_passed ();
}

static void
run_empty_term_and_already_complete (void)
{
  g_autoptr (GDBusConnection) connection = NULL;
  g_autoptr (GcalShellSearchProvider) provider = NULL;
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autoptr (GError) error = NULL;
  const gchar *empty_term[] = { "", NULL };
  const gchar *query_terms[] = { "doctor", NULL };
  SearchReply empty_reply = { 0, };
  SearchReply complete_reply = { 0, };

  provider = gcal_shell_search_provider_new ();
  connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  g_assert_no_error (error);
  g_assert_true (gcal_shell_search_provider_dbus_export (provider, connection, PROVIDER_PATH, &error));
  g_assert_no_error (error);

  /* A single empty string term must be rejected immediately without setting a filter. */
  g_clear_pointer (&last_filter, g_free);
  send_search (connection, "GetInitialResultSet", empty_term, &empty_reply);
  g_assert_true (wait_for_flag (&empty_reply.received));
  g_assert_true (empty_reply.ok);
  g_assert_cmpuint (empty_reply.n_results, ==, 0);
  g_assert_null (last_filter);

  /* Complete the timeline before searching: the search must complete immediately. */
  calendar = gcal_stub_calendar_new (NULL, &error);
  g_assert_no_error (error);
  g_signal_emit_by_name (test_manager, "calendar-added", calendar);

  send_search (connection, "GetInitialResultSet", query_terms, &complete_reply);
  g_assert_true (wait_for_flag (&complete_reply.received));
  g_assert_true (complete_reply.ok);

  gcal_shell_search_provider_dbus_unexport (provider, connection, PROVIDER_PATH);
}

static void
empty_term_and_already_complete_search (void)
{
  if (g_test_subprocess ())
    {
      run_empty_term_and_already_complete ();
      return;
    }

  g_test_trap_subprocess (NULL, 15 * G_TIME_SPAN_SECOND, G_TEST_SUBPROCESS_DEFAULT);
  g_test_trap_assert_passed ();
}

int
main (int argc,
      char **argv)
{
  g_test_init (&argc, &argv, NULL);

  adw_init ();

  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));

  g_test_add_func ("/shell-search-provider/activate-result", activate_result_finds_the_event);
  g_test_add_func ("/shell-search-provider/is-subscribed", provider_is_subscribed_to_its_timeline);
  g_test_add_func ("/shell-search-provider/metas-release-datetime", get_result_metas_releases_the_local_datetime);
  g_test_add_func ("/shell-search-provider/search-uses-every-term", search_uses_every_term);
  g_test_add_func ("/shell-search-provider/metas-skip-stale-ids", get_result_metas_skips_stale_ids);
  g_test_add_func ("/shell-search-provider/launch-search-completes", launch_search_completes);
  g_test_add_func ("/shell-search-provider/activate-stale-result", activate_stale_result_opens_calendar);
  g_test_add_func ("/shell-search-provider/provider-is-finalized", provider_is_finalized);
  g_test_add_func ("/shell-search-provider/search-escapes-quotes", search_escapes_quotes);
  g_test_add_func ("/shell-search-provider/superseded-search-is-answered", superseded_search_is_answered);
  g_test_add_func ("/shell-search-provider/empty-search-is-answered", empty_search_is_answered);
  g_test_add_func ("/shell-search-provider/empty-term-and-already-complete", empty_term_and_already_complete_search);

  return g_test_run ();
}
