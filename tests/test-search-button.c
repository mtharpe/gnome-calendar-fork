/* test-search-button.c
 *
 * Typing must wait for a pause before searching, and a newer search must
 * cancel the previous one.
 *
 * The test owns the button's debounce timer, so it decides when the pause is
 * over instead of racing the wall clock: the timer is a real main-loop source
 * that never expires on its own, and the test dispatches it. Every wait is
 * for a condition, with a generous bound. The window is never presented: the
 * debounce needs no frame clock, and Broadway's frame timings once aborted
 * this test under load.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <adwaita.h>
#include <libedataserver/libedataserver.h>
#include <string.h>

#include "gcal-application.h"
#include "gcal-search-button.h"
#include "gcal-search-engine.h"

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

static guint searches;
static char *last_query;
static GCancellable *last_cancellable;

/* The button asks the context for an engine; give it a real (unused) one. */
static GcalSearchEngine *test_engine;

GcalSearchEngine *__real_gcal_context_get_search_engine (GcalContext *context);
GcalSearchEngine *
__wrap_gcal_context_get_search_engine (GcalContext *context)
{
  g_assert_nonnull (test_engine);
  return test_engine;
}

void __real_gcal_search_engine_search (GcalSearchEngine *, const gchar *, GCancellable *, GAsyncReadyCallback, gpointer);
void
__wrap_gcal_search_engine_search (GcalSearchEngine      *engine,
                                  const gchar           *query,
                                  GCancellable          *cancellable,
                                  GAsyncReadyCallback    callback,
                                  gpointer               data)
{
  g_autoptr (GTask) task = NULL;

  searches++;
  g_free (last_query);
  last_query = g_strdup (query);
  g_set_object (&last_cancellable, cancellable);

  /* Complete the search so the callback releases the reference it was given. */
  task = g_task_new (engine, cancellable, callback, data);
  g_task_return_pointer (task, NULL, NULL);
}

/* The button whose debounce timer the test controls, and that timer. */
static gpointer controlled_button;
static guint debounce_id;
static guint debounce_interval;
static GSourceFunc debounce_func;
static gpointer debounce_data;
static guint debounces_armed;

guint __real_g_timeout_add (guint interval, GSourceFunc function, gpointer data);
guint
__wrap_g_timeout_add (guint       interval,
                      GSourceFunc function,
                      gpointer    data)
{
  if (!controlled_button || data != controlled_button)
    return __real_g_timeout_add (interval, function, data);

  /* A real source, so the button can remove it as usual, but one that never
   * expires during the test: dispatch_debounce() runs it. */
  debounce_id = __real_g_timeout_add (G_MAXUINT, function, data);
  debounce_interval = interval;
  debounce_func = function;
  debounce_data = data;
  debounces_armed++;
  return debounce_id;
}

static gboolean
debounce_pending (void)
{
  return debounce_id && g_main_context_find_source_by_id (NULL, debounce_id) != NULL;
}

/* The pause is over: run the pending debounce timer as its expiry would. */
static void
dispatch_debounce (void)
{
  g_assert_true (debounce_pending ());
  g_source_remove (debounce_id);
  debounce_id = 0;
  g_assert_false (debounce_func (debounce_data));
}

#define WAIT_BOUND (30 * G_TIME_SPAN_SECOND)

/* Spin the main loop until @condition holds; the bound only catches a hang. */
#define wait_until(condition) \
  G_STMT_START { \
    gint64 wait_deadline = g_get_monotonic_time () + WAIT_BOUND; \
    while (!(condition)) \
      { \
        g_assert_cmpint (g_get_monotonic_time (), <, wait_deadline); \
        g_main_context_iteration (NULL, FALSE); \
        g_usleep (1000); \
      } \
  } G_STMT_END

/* Flush what is ready, so a stray early search would be counted now. */
static void
flush_main_context (void)
{
  while (g_main_context_iteration (NULL, FALSE))
    ;
}

static GtkWidget *
new_controlled_button (GtkWidget **window_out)
{
  GtkWidget *window = gtk_window_new ();
  GtkWidget *button = g_object_new (GCAL_TYPE_SEARCH_BUTTON, NULL);

  gtk_window_set_child (GTK_WINDOW (window), button);
  controlled_button = button;
  debounce_id = 0;
  debounces_armed = 0;
  *window_out = window;
  return button;
}

static GtkWidget *
search_entry_of (GtkWidget *button)
{
  GtkWidget *entry = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (button), GCAL_TYPE_SEARCH_BUTTON, "entry"));

  g_assert_true (GTK_IS_SEARCH_ENTRY (entry));
  /* Emit search-changed promptly; the debounce being tested is the button's. */
  gtk_search_entry_set_search_delay (GTK_SEARCH_ENTRY (entry), 10);
  return entry;
}

/* Type @text at the end of the entry, as a user would, and wait until the
 * button has (re)started its debounce. Typing never empties the entry:
 * gtk_editable_set_text() would, and an emptied search entry reports the
 * change at once, which clears the search instead of debouncing it. */
static void
type_and_wait_for_debounce (GtkWidget   *entry,
                            const gchar *text)
{
  guint armed = debounces_armed;
  int position = g_utf8_strlen (gtk_editable_get_text (GTK_EDITABLE (entry)), -1);

  gtk_editable_insert_text (GTK_EDITABLE (entry), text, -1, &position);
  wait_until (debounces_armed > armed);
  g_assert_true (debounce_pending ());
  g_assert_cmpuint (debounce_interval, >, 0);
}

static void
search_is_debounced_and_cancelled (void)
{
  GtkWidget *window = NULL;
  GtkWidget *button = new_controlled_button (&window);
  GtkWidget *entry = search_entry_of (button);
  g_autoptr (GCancellable) first = NULL;
  guint typed_id;

  searches = 0;

  /* Typing starts the debounce; nothing is searched while it runs. */
  type_and_wait_for_debounce (entry, "ab");
  typed_id = debounce_id;
  flush_main_context ();
  g_assert_cmpuint (searches, ==, 0);

  /* More typing restarts it: the earlier timer is gone, still no search. */
  type_and_wait_for_debounce (entry, "c");
  g_assert_cmpuint (debounce_id, !=, typed_id);
  g_assert_null (g_main_context_find_source_by_id (NULL, typed_id));
  flush_main_context ();
  g_assert_cmpuint (searches, ==, 0);

  /* The pause ends: one search, for the latest text. */
  dispatch_debounce ();
  g_assert_cmpuint (searches, ==, 1);
  g_assert_nonnull (last_query);
  g_assert_nonnull (strstr (last_query, "\"abc\""));
  g_assert_nonnull (last_cancellable);
  first = g_object_ref (last_cancellable);
  g_assert_false (g_cancellable_is_cancelled (first));

  /* A newer search cancels the previous one when it starts, not before. */
  type_and_wait_for_debounce (entry, "d");
  flush_main_context ();
  g_assert_cmpuint (searches, ==, 1);
  g_assert_false (g_cancellable_is_cancelled (first));
  dispatch_debounce ();
  g_assert_cmpuint (searches, ==, 2);
  g_assert_nonnull (strstr (last_query, "\"abcd\""));
  g_assert_true (g_cancellable_is_cancelled (first));

  controlled_button = NULL;
  gtk_window_destroy (GTK_WINDOW (window));
  g_clear_pointer (&last_query, g_free);
  g_clear_object (&last_cancellable);
}

static void
search_does_not_leak_the_button (void)
{
  GtkWidget *window = NULL;
  GtkWidget *button = new_controlled_button (&window);
  GtkWidget *entry = search_entry_of (button);
  guint before = searches;

  g_object_add_weak_pointer (G_OBJECT (button), (gpointer *) &button);
  type_and_wait_for_debounce (entry, "leak");
  dispatch_debounce ();
  g_assert_cmpuint (searches, ==, before + 1);

  controlled_button = NULL;
  gtk_window_destroy (GTK_WINDOW (window));

  /* The completed search must not keep the button alive: once its callback
   * has run, nothing holds the button. */
  wait_until (button == NULL);
  g_clear_pointer (&last_query, g_free);
  g_clear_object (&last_cancellable);
}

/* A stub contains? that records the text it is asked to match. */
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
  result->value.boolean = TRUE;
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

/* Typed quotes and backslashes made the query invalid, so nothing was found. */
static void
query_escapes_text (void)
{
  GtkWidget *window = NULL;
  GtkWidget *button = new_controlled_button (&window);
  GtkWidget *entry = search_entry_of (button);
  g_autoptr (GPtrArray) recorded = NULL;
  const gchar *typed = "a\"b\\c'd";
  guint before = searches;

  type_and_wait_for_debounce (entry, typed);
  dispatch_debounce ();
  g_assert_cmpuint (searches, ==, before + 1);
  g_assert_nonnull (last_query);
  g_test_message ("query: %s", last_query);

  /* The query is well formed and asks for exactly what was typed. */
  recorded = evaluate_query (last_query);
  g_assert_cmpuint (recorded->len, ==, 1);
  g_assert_cmpstr (g_ptr_array_index (recorded, 0), ==, "summary=a\"b\\c'd");

  controlled_button = NULL;
  gtk_window_destroy (GTK_WINDOW (window));
  g_clear_pointer (&last_query, g_free);
  g_clear_object (&last_cancellable);
}

static void
dispose_cancels_timer_and_search (void)
{
  GtkWidget *window = NULL;
  GtkWidget *button = new_controlled_button (&window);
  GtkWidget *entry = search_entry_of (button);
  g_autoptr (GCancellable) in_flight = NULL;
  g_autoptr (GtkWidget) held_button = g_object_ref (button);

  /* Pending debounce timer must be removed during dispose, even if an extra
   * reference keeps the widget from finalizing immediately. */
  type_and_wait_for_debounce (entry, "pending");
  g_assert_true (debounce_pending ());

  controlled_button = NULL;
  gtk_window_destroy (GTK_WINDOW (window));
  g_object_run_dispose (G_OBJECT (held_button));
  g_assert_false (debounce_pending ());
  g_clear_object (&held_button);

  /* Active search cancellable must be cancelled during dispose too. */
  button = new_controlled_button (&window);
  entry = search_entry_of (button);
  held_button = g_object_ref (button);

  type_and_wait_for_debounce (entry, "active");
  dispatch_debounce ();
  g_assert_nonnull (last_cancellable);
  in_flight = g_object_ref (last_cancellable);
  g_assert_false (g_cancellable_is_cancelled (in_flight));

  controlled_button = NULL;
  gtk_window_destroy (GTK_WINDOW (window));
  g_object_run_dispose (G_OBJECT (held_button));
  g_assert_true (g_cancellable_is_cancelled (in_flight));

  flush_main_context ();
  g_clear_object (&held_button);
  g_clear_pointer (&last_query, g_free);
  g_clear_object (&last_cancellable);
}

int
main (int argc, char **argv)
{
  int status;

  gtk_test_init (&argc, &argv, NULL);
  adw_init ();

  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  test_engine = gcal_search_engine_new ();

  g_test_add_func ("/search-button/debounce-and-cancel", search_is_debounced_and_cancelled);
  g_test_add_func ("/search-button/does-not-leak-button", search_does_not_leak_the_button);
  g_test_add_func ("/search-button/query-escapes-text", query_escapes_text);
  g_test_add_func ("/search-button/dispose-cancels-timer-and-search", dispose_cancels_timer_and_search);

  status = g_test_run ();
  g_application_set_default (NULL);
  g_clear_object (&test_engine);
  return status;
}
