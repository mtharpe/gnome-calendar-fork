/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The event popover's header, invitees, notes and reply row. Replies are
 * written to a fixture backend only; nothing is ever sent. */
#include <libecal/libecal.h>

#include "gcal-application.h"
#include "gcal-event-invitees.h"
#include "gcal-event-popover.h"
#include "gcal-event-widget.h"
#include "gcal-event-reply.h"
#include "gcal-inbox-button.h"
#include "gcal-invitation-inbox.h"
#include "gcal-series-test-backend.h"
#include "gcal-stub-calendar.h"
#include "gcal-timeline.h"
#include "gcal-utils.h"
#include "gcal-window.h"

#include <adwaita.h>
#include <geoclue.h>
#include <locale.h>
#ifdef GDK_WINDOWING_WAYLAND
#include <gdk/wayland/gdkwayland.h>
#endif

/* Same isolation as the other GTK tests: no auto-started or system-bus services. */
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
  if (bus == G_BUS_TYPE_SYSTEM) bus = G_BUS_TYPE_SESSION;
  __real_g_dbus_proxy_new_for_bus (bus, flags | G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
    info, name, path, interface, cancel, callback, data);
}

/* Exporting an event must release its GtkFileDialog. */
static gboolean capture_export_dialog;
static gboolean export_dialog_created;
static GtkFileDialog *export_dialog;

GtkFileDialog *__real_gtk_file_dialog_new (void);
GtkFileDialog *
__wrap_gtk_file_dialog_new (void)
{
  GtkFileDialog *dialog = __real_gtk_file_dialog_new ();

  if (capture_export_dialog)
    {
      export_dialog_created = TRUE;
      export_dialog = dialog;
      g_object_add_weak_pointer (G_OBJECT (dialog), (gpointer *) &export_dialog);
    }

  return dialog;
}

void __real_gtk_file_dialog_save (GtkFileDialog *, GtkWindow *, GCancellable *, GAsyncReadyCallback, gpointer);
void
__wrap_gtk_file_dialog_save (GtkFileDialog      *dialog,
                             GtkWindow          *parent,
                             GCancellable       *cancellable,
                             GAsyncReadyCallback callback,
                             gpointer            user_data)
{
  /* No portal in the test bus; the dialog itself is what is under test. */
}

/* Ownership of the invitee array: the popover must release it on finalize. */
static gboolean count_invitees;
static guint invitees_freed;

static void
count_invitee_free (gpointer data)
{
  GcalInvitee *invitee = data;

  invitees_freed++;
  g_free (invitee->name);
  g_free (invitee->address);
  g_free (invitee);
}

GPtrArray *__real_gcal_event_dup_invitees (GcalEvent *, const gchar * const *);
GPtrArray *
__wrap_gcal_event_dup_invitees (GcalEvent *event, const gchar * const *my_addresses)
{
  GcalInvitee *invitee;
  GPtrArray *invitees;

  if (!count_invitees)
    return __real_gcal_event_dup_invitees (event, my_addresses);

  invitee = g_new0 (GcalInvitee, 1);
  invitee->name = g_strdup ("Test Invitee");
  invitee->address = g_strdup ("invitee@example.org");
  invitee->is_person = TRUE;
  invitees = g_ptr_array_new_with_free_func (count_invitee_free);
  g_ptr_array_add (invitees, invitee);
  return invitees;
}

/* The stub calendar has no client; it is writable unless a test says otherwise. */
gboolean __wrap_gcal_calendar_is_read_only (GcalCalendar *calendar);
gboolean
__wrap_gcal_calendar_is_read_only (GcalCalendar *calendar)
{
  return GPOINTER_TO_INT (g_object_get_data (G_OBJECT (calendar), "test-read-only"));
}

/* The manager the popover saves replies through: a fixture backend. */
static GcalManager *test_manager;
GcalManager *__real_gcal_context_get_manager (GcalContext *context);
GcalManager *__wrap_gcal_context_get_manager (GcalContext *context);
GcalManager *
__wrap_gcal_context_get_manager (GcalContext *context)
{
  return test_manager ? test_manager : __real_gcal_context_get_manager (context);
}

/* The manager normally creates its timeline in startup(); the fixture uses a
 * standalone one so tests can observe the pending-decline set. */
static GcalTimeline *test_timeline;

GcalTimeline *__real_gcal_manager_get_timeline (GcalManager *manager);
GcalTimeline *
__wrap_gcal_manager_get_timeline (GcalManager *manager)
{
  return test_timeline ? test_timeline : __real_gcal_manager_get_timeline (manager);
}

/* A GcalWindow reads the calendar list while constructing; the fixture manager
 * never ran startup(), so its client table is absent. */
GList *__real_gcal_manager_get_calendars (GcalManager *manager);
GList *
__wrap_gcal_manager_get_calendars (GcalManager *manager)
{
  return NULL;
}

/* The detail must be closed before the reply scope is asked. GtkPopover's
 * mapped/visible state is not reliable under the headless test display, so
 * record the popup/popdown calls and their order instead. */
static gboolean scope_asked;
static gboolean popover_popped_down_before_scope;
static GtkPopover *last_popped_down;
static guint popup_count;
static GtkWidget *scope_parent;
static gboolean scope_parent_has_window;

void __real_gtk_popover_popdown (GtkPopover *);
void
__wrap_gtk_popover_popdown (GtkPopover *popover)
{
  last_popped_down = popover;
  __real_gtk_popover_popdown (popover);
}

void __real_gtk_popover_popup (GtkPopover *);
void
__wrap_gtk_popover_popup (GtkPopover *popover)
{
  popup_count++;
  __real_gtk_popover_popup (popover);
}

void __real_gcal_util_ask_reply_scope (GtkWidget *, GcalAskReplyScopeCallback, gpointer);
void
__wrap_gcal_util_ask_reply_scope (GtkWidget                 *parent,
                                  GcalAskReplyScopeCallback  callback,
                                  gpointer                   data)
{
  GtkRoot *root = gtk_widget_get_root (parent);

  scope_asked = TRUE;
  popover_popped_down_before_scope = last_popped_down != NULL;
  scope_parent = parent;
  scope_parent_has_window = root && GTK_IS_WINDOW (root);
  __real_gcal_util_ask_reply_scope (parent, callback, data);
}

/* The failed-reply toast is shown through the window; record its message and
 * the window it was asked to show it on. */
static gchar *toast_message;
static GtkWindow *toast_window;

void __real_gcal_window_show_toast (GtkWindow *, const gchar *);
void
__wrap_gcal_window_show_toast (GtkWindow *window, const gchar *message)
{
  g_free (toast_message);
  toast_message = g_strdup (message);
  toast_window = window;
}

/* A real GcalWindow creates a weather service; no Geoclue on the test bus.
 * Answer the lookup as cancelled, which the service ignores quietly. */
void __real_gclue_simple_new (const char *, GClueAccuracyLevel, GCancellable *, GAsyncReadyCallback, gpointer);
void
__wrap_gclue_simple_new (const char         *desktop_id,
                         GClueAccuracyLevel  accuracy,
                         GCancellable       *cancellable,
                         GAsyncReadyCallback callback,
                         gpointer            data)
{
  g_autoptr (GTask) task = g_task_new (NULL, cancellable, callback, data);

  g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "No Geoclue in tests");
}

GClueSimple *__real_gclue_simple_new_finish (GAsyncResult *, GError **);
GClueSimple *
__wrap_gclue_simple_new_finish (GAsyncResult *result,
                                GError      **error)
{
  return g_task_propagate_pointer (G_TASK (result), error);
}

/* Dialogs are recorded instead of shown, and the test answers them. */
static GPtrArray *presented;
static GPtrArray *presented_on;
static AdwDialog *asked;
static GAsyncReadyCallback asked_callback;
static gpointer asked_data;
static const gchar *asked_answer;

void __wrap_adw_dialog_present (AdwDialog *dialog, GtkWidget *parent);
void
__wrap_adw_dialog_present (AdwDialog *dialog, GtkWidget *parent)
{
  g_assert_nonnull (gtk_widget_get_root (parent));
  g_ptr_array_add (presented, g_object_ref_sink (dialog));
  g_ptr_array_add (presented_on, parent);
}

static void answer (const gchar *id);
static void
on_choose_cancelled (GCancellable *cancellable, gpointer unused)
{
  if (asked)
    answer (adw_alert_dialog_get_close_response (ADW_ALERT_DIALOG (asked)));
}

void __wrap_adw_alert_dialog_choose (AdwAlertDialog *, GtkWidget *, GCancellable *, GAsyncReadyCallback, gpointer);
void
__wrap_adw_alert_dialog_choose (AdwAlertDialog      *dialog,
                                GtkWidget           *parent,
                                GCancellable        *cancellable,
                                GAsyncReadyCallback  callback,
                                gpointer             data)
{
  g_assert_null (asked);
  asked = g_object_ref_sink (ADW_DIALOG (dialog));
  asked_callback = callback;
  asked_data = data;
  /* Like libadwaita: cancelling answers with the close response. */
  if (cancellable)
    g_signal_connect (cancellable, "cancelled", G_CALLBACK (on_choose_cancelled), NULL);
}

const char *__wrap_adw_alert_dialog_choose_finish (AdwAlertDialog *dialog, GAsyncResult *result);
const char *
__wrap_adw_alert_dialog_choose_finish (AdwAlertDialog *dialog, GAsyncResult *result)
{
  return asked_answer;
}

/* A launch that fails the way a sandbox without a browser/portal does. */
static gchar *launched_uri;
static gboolean uri_launch_dismissed;

void __real_gtk_uri_launcher_launch (GtkUriLauncher *, GtkWindow *, GCancellable *, GAsyncReadyCallback, gpointer);
void
__wrap_gtk_uri_launcher_launch (GtkUriLauncher      *launcher,
                                GtkWindow           *parent,
                                GCancellable        *cancellable,
                                GAsyncReadyCallback  callback,
                                gpointer             data)
{
  g_autoptr (GTask) task = g_task_new (launcher, cancellable, callback, data);

  g_free (launched_uri);
  launched_uri = g_strdup (gtk_uri_launcher_get_uri (launcher));

  if (uri_launch_dismissed)
    g_task_return_new_error (task, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED, "Dismissed by user");
  else
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "No application is available");
}

gboolean __real_gtk_uri_launcher_launch_finish (GtkUriLauncher *, GAsyncResult *, GError **);
gboolean
__wrap_gtk_uri_launcher_launch_finish (GtkUriLauncher *launcher, GAsyncResult *result, GError **error)
{
  return g_task_propagate_boolean (G_TASK (result), error);
}

/* Answers the recorded dialog with the response @id. */
static void
answer (const gchar *id)
{
  g_assert_nonnull (asked);
  g_autoptr (AdwDialog) dialog = g_steal_pointer (&asked);
  g_autoptr (GTask) result = g_task_new (dialog, NULL, NULL, NULL);
  g_task_return_boolean (result, TRUE);
  asked_answer = id;
  asked_callback (G_OBJECT (dialog), G_ASYNC_RESULT (result), asked_data);
}

/* The calendar's account type; "google" delivers replies by saving. */
static const gchar *collection_backend = "google";
/* Its CalDAV resource; on Google the user's own calendar is named by the address. */
static const gchar *resource_path = "/caldav/v2/me%40work.example/events";

#define HEAD "BEGIN:VEVENT\nUID:pop@example\nDTSTAMP:20261101T000000Z\nDTSTART:20261120T100000Z\nDTEND:20261120T110000Z\nSUMMARY:Team sync\n"
#define TAIL "END:VEVENT\n"
#define MY_ADDRESS "me@work.example"
#define CALENDAR_NAME "Work calendar"

typedef struct
{
  GtkWidget *window;
  GtkWidget *anchor;
  GtkWidget *popover;
  GcalEvent *event;
  SeriesBackend *backend;
} Fixture;

static GcalEvent *
make_event (const gchar *body)
{
  g_autoptr (ECalComponent) component = NULL;
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autofree gchar *ics = g_strconcat (HEAD, body, TAIL, NULL);
  g_autoptr (GError) error = NULL;
  ESourceAuthentication *auth;
  GcalEvent *event;

  component = e_cal_component_new_from_string (ics);
  g_assert_nonnull (component);

  g_autoptr (ESource) collection = e_source_new_with_uid ("account", NULL, NULL);
  e_source_backend_set_backend_name (e_source_get_extension (collection, E_SOURCE_EXTENSION_COLLECTION),
                                     collection_backend);
  g_autoptr (ESource) source = e_source_new_with_uid ("stub", NULL, NULL);
  e_source_set_parent (source, "account");
  ESourceWebdav *webdav = e_source_get_extension (source, E_SOURCE_EXTENSION_WEBDAV_BACKEND);
  e_source_webdav_set_resource_path (webdav, resource_path);
  e_source_webdav_set_calendar_auto_schedule (webdav, FALSE); /* The EDS default */
  calendar = g_initable_new (GCAL_TYPE_STUB_CALENDAR, NULL, &error,
                             "source", source, "parent-source", collection, NULL);
  g_assert_no_error (error);
  e_source_set_display_name (gcal_calendar_get_source (calendar), CALENDAR_NAME);
  /* The account the calendar signs in with is the user's own address. */
  auth = e_source_get_extension (gcal_calendar_get_source (calendar), E_SOURCE_EXTENSION_AUTHENTICATION);
  e_source_authentication_set_user (auth, MY_ADDRESS);
  event = gcal_event_new (calendar, component, &error);
  g_assert_no_error (error);
  return event;
}

static gchar *
attendees (guint n)
{
  GString *s = g_string_new ("ORGANIZER;CN=Olive Organizer:mailto:olive@org.example\n");
  for (guint i = 1; i < n; i++)
    g_string_append_printf (s, "ATTENDEE;CN=Person %u;PARTSTAT=ACCEPTED:mailto:p%u@x.example\n", i, i);
  return g_string_free (s, FALSE);
}

/* Shows @event (taking it) in a new popover. */
static void
build_with (Fixture *f, GcalEvent *event)
{
  f->event = event;
  f->popover = gcal_event_popover_new (f->event);
  f->anchor = gtk_label_new ("anchor");
  f->window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (f->window), 800, 2000);
  gtk_window_set_child (GTK_WINDOW (f->window), f->anchor);
  gtk_widget_set_parent (f->popover, f->anchor);
  /* Other tests share the display; losing focus to them must not close the popover. */
  gtk_popover_set_autohide (GTK_POPOVER (f->popover), FALSE);
}

static void
build (Fixture *f, const gchar *body)
{
  build_with (f, make_event (body));
}

/* A real GcalWindow with the production wiring: closing the detail unparents
 * it, exactly as gcal_event_widget_show_preview() arranges. The popover is
 * weak-pointed into the fixture so its destruction cannot leave a stale
 * pointer for teardown. */
static void
build_in_gcal_window (Fixture *f, GcalEvent *event)
{
  g_autoptr (GDateTime) now = g_date_time_new_now_local ();
  GtkWidget *window;

  /* A detached window: the test application never emits startup, so it cannot
   * own application windows. The window still uses the default context. */
  window = g_object_new (GCAL_TYPE_WINDOW, "active-date", now, NULL);

  f->event = event;
  f->window = window;
  /* GcalWindow owns its content (AdwApplicationWindow rejects set_child); the
   * popover is parented to that content for its root. */
  f->anchor = adw_application_window_get_content (ADW_APPLICATION_WINDOW (window));
  g_assert_nonnull (f->anchor);
  f->popover = gcal_event_popover_new (f->event);
  g_object_add_weak_pointer (G_OBJECT (f->popover), (gpointer *) &f->popover);
  gtk_widget_set_parent (f->popover, f->anchor);
  /* Point at a small spot, as an event widget does, with room around it for
   * the whole popover (about 416x357, centred above the spot) in an 800x600
   * or larger window. A Wayland compositor may otherwise shrink the popup below
   * its minimum width instead of sliding it (weston: the full content gave 46,
   * a spot at 16,16 gave 224), and GTK then pops it down. */
  gtk_popover_set_pointing_to (GTK_POPOVER (f->popover), &(GdkRectangle) { 400, 400, 1, 1 });
  gtk_popover_set_autohide (GTK_POPOVER (f->popover), FALSE);
  g_signal_connect_swapped (f->popover, "closed", G_CALLBACK (gtk_widget_unparent), f->popover);
}

static void
setup (Fixture *f, gconstpointer unused)
{
  GcalContext *context;
  GSettings *settings;

  collection_backend = "google";
  resource_path = "/caldav/v2/me%40work.example/events";
  presented = g_ptr_array_new_with_free_func (g_object_unref);
  presented_on = g_ptr_array_new ();
  f->backend = series_backend_new ();
  test_manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", f->backend, NULL);
  test_timeline = gcal_timeline_new ();

  /* Declining hides the event at once; the views hide declined meetings. */
  context = gcal_application_get_context (GCAL_DEFAULT_APPLICATION);
  settings = gcal_context_get_settings (context);
  g_settings_set_boolean (settings, "hide-declined-events", TRUE);
  g_settings_sync ();
  g_object_set (test_timeline, "hide-declined", TRUE, NULL);

  scope_asked = FALSE;
  popover_popped_down_before_scope = FALSE;
  last_popped_down = NULL;
  popup_count = 0;
  scope_parent = NULL;
  scope_parent_has_window = FALSE;
  g_clear_pointer (&toast_message, g_free);
  toast_window = NULL;
  g_clear_pointer (&launched_uri, g_free);
  uri_launch_dismissed = FALSE;
}

static void
teardown_widgets (Fixture *f)
{
  if (f->popover)
    gtk_widget_unparent (f->popover);
  if (f->window)
    gtk_window_destroy (GTK_WINDOW (f->window));
  g_clear_object (&f->event);
  while (g_main_context_iteration (NULL, FALSE))
    ;
}

static void
teardown (Fixture *f, gconstpointer unused)
{
  teardown_widgets (f);
  g_clear_object (&asked);
  g_clear_pointer (&presented, g_ptr_array_unref);
  g_clear_pointer (&presented_on, g_ptr_array_unref);
  g_clear_object (&test_timeline);
  g_clear_object (&test_manager);
  g_clear_object (&f->backend);
  g_clear_pointer (&toast_message, g_free);
  toast_window = NULL;
  g_clear_pointer (&launched_uri, g_free);
  uri_launch_dismissed = FALSE;
}

static void
popover_releases_invitees (Fixture *f, gconstpointer unused)
{
  invitees_freed = 0;
  count_invitees = TRUE;
  build (f, "ORGANIZER;CN=Olive Organizer:mailto:olive@org.example\n"
            "ATTENDEE;CN=Me;PARTSTAT=ACCEPTED:mailto:" MY_ADDRESS "\n");
  count_invitees = FALSE;
  g_assert_cmpuint (invitees_freed, ==, 0);

  gtk_widget_unparent (f->popover);
  f->popover = NULL;
  while (g_main_context_iteration (NULL, FALSE))
    ;

  /* The popover owns the invitee array and must release it on finalize. */
  g_assert_cmpuint (invitees_freed, ==, 1);
}

static void
count_paint (GdkFrameClock *clock, guint *painted)
{
  (*painted)++;
}

static void
wait_for_paints (GtkWidget *widget, guint n)
{
  GdkFrameClock *clock = gtk_widget_get_frame_clock (widget);
  g_assert_nonnull (clock);
  guint painted = 0;
  gulong handler = g_signal_connect (clock, "after-paint", G_CALLBACK (count_paint), &painted);
  gint64 deadline = g_get_monotonic_time () + 20 * G_TIME_SPAN_SECOND;
  while (painted < n)
    {
      g_assert_cmpint (g_get_monotonic_time (), <, deadline);
      gdk_frame_clock_request_phase (clock, GDK_FRAME_CLOCK_PHASE_AFTER_PAINT);
      g_main_context_iteration (NULL, TRUE);
    }
  g_signal_handler_disconnect (clock, handler);
}

/* Presents the window, pops the popover up and waits until it has painted. */
static void
show (Fixture *f)
{
  gtk_window_present (GTK_WINDOW (f->window));
  gint64 deadline = g_get_monotonic_time () + 20 * G_TIME_SPAN_SECOND;
  while (!gtk_widget_get_mapped (f->anchor))
    {
      g_assert_cmpint (g_get_monotonic_time (), <, deadline);
      g_main_context_iteration (NULL, TRUE);
    }
  wait_for_paints (f->anchor, 1);
  gtk_popover_popup (GTK_POPOVER (f->popover));
  while (!gtk_widget_get_mapped (f->popover))
    {
      g_assert_cmpint (g_get_monotonic_time (), <, deadline);
      g_main_context_iteration (NULL, TRUE);
    }
  wait_for_paints (f->popover, 2);
}

static GtkWidget *
child (Fixture *f, const gchar *name)
{
  GtkWidget *w = (GtkWidget *) gtk_widget_get_template_child (f->popover, GCAL_TYPE_EVENT_POPOVER, name);
  g_assert_nonnull (w);
  return w;
}

static GPtrArray *
rows (Fixture *f)
{
  GPtrArray *out = g_ptr_array_new ();
  for (GtkWidget *w = gtk_widget_get_first_child (child (f, "invitees_list")); w; w = gtk_widget_get_next_sibling (w))
    g_ptr_array_add (out, w);
  return out;
}

static guint
visible_rows (Fixture *f)
{
  g_autoptr (GPtrArray) list = rows (f);
  guint n = 0;
  for (guint i = 0; i < list->len; i++)
    n += gtk_widget_get_visible (g_ptr_array_index (list, i));
  return n;
}

/* Whether some label inside the widget reads exactly text, and whether it has the given style class. */
static GtkWidget *
find_label (GtkWidget *widget, const gchar *text)
{
  if (GTK_IS_LABEL (widget) && g_strcmp0 (gtk_label_get_text (GTK_LABEL (widget)), text) == 0)
    return widget;
  for (GtkWidget *w = gtk_widget_get_first_child (widget); w; w = gtk_widget_get_next_sibling (w))
    {
      GtkWidget *found = find_label (w, text);
      if (found)
        return found;
    }
  return NULL;
}

static void
invitees_shown (Fixture *f, gconstpointer unused)
{
  build (f, "ORGANIZER;CN=Olive Organizer:mailto:olive@org.example\n"
            "ATTENDEE;CN=Olive Organizer;PARTSTAT=ACCEPTED:mailto:olive@org.example\n"
            "ATTENDEE;CN=Sam Partner;PARTSTAT=TENTATIVE:mailto:sam@x.example\n"
            "ATTENDEE;CN=Me;PARTSTAT=NEEDS-ACTION:mailto:" MY_ADDRESS "\n");
  show (f);

  const gchar * const mine[] = { MY_ADDRESS, NULL };
  g_autoptr (GPtrArray) invitees = gcal_event_dup_invitees (f->event, mine);
  g_autofree gchar *heading = gcal_invitees_dup_heading (invitees);

  g_assert_true (gtk_widget_get_visible (child (f, "invitees_box")));
  g_assert_cmpstr (gtk_label_get_text (GTK_LABEL (child (f, "invitees_heading_label"))), ==, heading);
  /* Section labels, like the mockup's: small and dimmed. */
  g_assert_true (gtk_widget_has_css_class (child (f, "invitees_heading_label"), "caption-heading"));
  g_assert_true (gtk_widget_has_css_class (child (f, "invitees_heading_label"), "dimmed"));
  g_autofree gchar *list_error = gtk_test_accessible_check_property (GTK_ACCESSIBLE (child (f, "invitees_list")),
                                                                     GTK_ACCESSIBLE_PROPERTY_LABEL, "Invitees");
  if (list_error)
    g_error ("%s", list_error);

  g_autoptr (GPtrArray) list = rows (f);
  g_assert_cmpuint (list->len, ==, 3);

  GtkWidget *first = g_ptr_array_index (list, 0);
  g_assert_nonnull (find_label (first, "Olive Organizer"));
  GtkWidget *tag = find_label (first, "organizer");
  g_assert_nonnull (tag);
  g_assert_true (gtk_widget_has_css_class (tag, "dimmed"));
  g_assert_true (gtk_widget_has_css_class (tag, "caption"));
  GtkWidget *mark = find_label (first, "✓");
  g_assert_nonnull (mark);
  g_assert_true (gtk_widget_has_css_class (mark, "success"));

  GtkWidget *maybe = find_label (g_ptr_array_index (list, 1), "?");
  g_assert_nonnull (maybe);
  g_assert_true (gtk_widget_has_css_class (maybe, "warning"));
  g_assert_null (find_label (g_ptr_array_index (list, 1), "organizer"));

  GtkWidget *you = g_ptr_array_index (list, 2);
  g_assert_nonnull (find_label (you, "You"));
  g_assert_null (find_label (you, "Me"));
  g_assert_true (gtk_widget_has_css_class (find_label (you, "•"), "dimmed"));
}

static void
no_invitees_hidden (Fixture *f, gconstpointer unused)
{
  build (f, "DESCRIPTION:Just notes\n");
  show (f);
  g_assert_false (gtk_widget_get_visible (child (f, "invitees_box")));
}

static void
show_all (Fixture *f, gconstpointer unused)
{
  g_autofree gchar *body = attendees (9);
  build (f, body);
  show (f);

  GtkWidget *button = child (f, "show_all_button");
  g_assert_cmpuint (visible_rows (f), ==, 4);
  g_assert_true (gtk_widget_get_visible (button));
  g_assert_cmpstr (gtk_button_get_label (GTK_BUTTON (button)), ==, "Show all 9 invitees");

  g_signal_emit_by_name (button, "clicked");
  wait_for_paints (f->popover, 2);

  g_assert_cmpuint (visible_rows (f), ==, 9);
  g_assert_false (gtk_widget_get_visible (button));
  /* Focus moves to the list instead of being lost; rows aren't tab stops. */
  g_assert_true (gtk_widget_is_focus (child (f, "invitees_list")));
  g_autoptr (GPtrArray) list = rows (f);
  for (guint i = 0; i < list->len; i++)
    g_assert_false (gtk_widget_get_focusable (g_ptr_array_index (list, i)));
}

static gint
expanded_height (guint people)
{
  Fixture f = { 0, };
  g_autofree gchar *body = attendees (people);
  build (&f, body);
  show (&f);
  g_signal_emit_by_name (child (&f, "show_all_button"), "clicked");
  wait_for_paints (f.popover, 2);
  g_assert_cmpuint (visible_rows (&f), ==, people);
  gint natural = 0;
  /* The popover's content: what grows with the list, without the arrow and shadow. */
  gtk_widget_measure (gtk_popover_get_child (GTK_POPOVER (f.popover)), GTK_ORIENTATION_VERTICAL, -1, NULL, &natural, NULL, NULL);
  teardown_widgets (&f);
  return natural;
}

static void
many_invitees_bounded (Fixture *f, gconstpointer unused)
{
  gint nine = expanded_height (9);
  gint forty = expanded_height (40);
  g_assert_cmpint (nine, >, 0);
  g_assert_cmpint (forty, <=, nine + 1);
}

static void
calendar_name (Fixture *f, gconstpointer unused)
{
  build (f, "");
  show (f);
  const gchar *text = gtk_label_get_text (GTK_LABEL (child (f, "date_time_label")));
  g_assert_true (g_str_has_suffix (text, " · " CALENDAR_NAME));
  g_assert_cmpuint (strlen (text), >, strlen (" · " CALENDAR_NAME));
}

static void
no_notes_no_band (Fixture *f, gconstpointer unused)
{
  /* Nothing but the Teams join block that Outlook adds. */
#define TEAMS_DELIMITER "________________________________________________________________________________"
  build (f, "DESCRIPTION:" TEAMS_DELIMITER "\\nMicrosoft Teams meeting\\n"
            "Join: https://teams.microsoft.com/meet/123456789?p=fixture\\n" TEAMS_DELIMITER "\n");
  show (f);
  g_assert_false (gtk_widget_get_visible (child (f, "description_scrolled_window")));
  g_assert_true (gtk_widget_get_visible (child (f, "meetings_box")));
  g_assert_nonnull (gtk_widget_get_first_child (child (f, "meetings_listbox")));
}

static void
accessible_labels (Fixture *f, gconstpointer unused)
{
  build (f, "ORGANIZER;CN=Olive Organizer:mailto:olive@org.example\n"
            "ATTENDEE;CN=Olive Organizer;PARTSTAT=ACCEPTED:mailto:olive@org.example\n"
            "ATTENDEE;CN=Sam Partner;PARTSTAT=DECLINED:mailto:sam@x.example\n"
            "ATTENDEE;CN=Al;PARTSTAT=TENTATIVE:mailto:al@x.example\n"
            "ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:" MY_ADDRESS "\n");
  show (f);
  g_autoptr (GPtrArray) list = rows (f);
  const gchar *expected[] = {
    "Olive Organizer, Accepted, organizer",
    "Sam Partner, Declined",
    "Al, Maybe",
    "You, No reply",
  };
  g_assert_cmpuint (list->len, ==, G_N_ELEMENTS (expected));
  for (guint i = 0; i < G_N_ELEMENTS (expected); i++)
    {
      g_autofree gchar *error = gtk_test_accessible_check_property (GTK_ACCESSIBLE (g_ptr_array_index (list, i)),
                                                                    GTK_ACCESSIBLE_PROPERTY_LABEL, expected[i]);
      if (error)
        g_error ("row %u: %s", i, error);
    }
  g_assert_true (gtk_widget_has_css_class (find_label (g_ptr_array_index (list, 1), "✗"), "error"));
}

static void
organizer_without_entry (Fixture *f, gconstpointer unused)
{
  build (f, "ORGANIZER;CN=Olive Organizer:mailto:olive@org.example\n"
            "ATTENDEE;CN=Al;PARTSTAT=ACCEPTED:mailto:al@x.example\n");
  show (f);
  g_autoptr (GPtrArray) list = rows (f);
  GtkWidget *first = g_ptr_array_index (list, 0);
  g_autofree gchar *error = gtk_test_accessible_check_property (GTK_ACCESSIBLE (first), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                                                "Olive Organizer, organizer");
  if (error)
    g_error ("%s", error);
  g_assert_null (find_label (first, "•"));
  g_assert_null (find_label (first, "✓"));
}

static void
notes_heading (Fixture *f, gconstpointer unused)
{
  build (f, "DESCRIPTION:Agenda & next steps\n");
  show (f);
  GtkWidget *heading = child (f, "notes_heading_label");
  g_assert_true (gtk_widget_get_visible (heading));
  g_assert_cmpstr (gtk_label_get_text (GTK_LABEL (heading)), ==, "Notes");
  g_assert_true (gtk_widget_has_css_class (heading, "caption-heading"));
  g_assert_true (gtk_widget_has_css_class (heading, "dimmed"));
}

static void
no_notes_no_heading (Fixture *f, gconstpointer unused)
{
  build (f, "");
  show (f);
  g_assert_false (gtk_widget_get_visible (child (f, "notes_heading_label")));
}

/*
 * Reply row
 */

#define ORGANIZER "ORGANIZER;CN=Olive Organizer:mailto:olive@org.example\n" \
                  "ATTENDEE;CN=Olive Organizer;PARTSTAT=ACCEPTED:mailto:olive@org.example\n"
#define INVITE(partstat) ORGANIZER "ATTENDEE;CN=Me;PARTSTAT=" partstat ";RSVP=TRUE:mailto:" MY_ADDRESS "\n"
#define SERIES_KEY "pop@example|"
#define INVITE_WITH(partstat) ORGANIZER "ATTENDEE;CN=Me;PARTSTAT=", partstat, ";RSVP=TRUE:mailto:" MY_ADDRESS "\n"

/* Builds a popover for @body, an invitation also stored in the fixture backend. */
static void
build_invitation (Fixture *f, const gchar *body)
{
  build (f, body);
  series_backend_put (f->backend, gcal_event_get_component (f->event));
}

/* A generated occurrence of the stored series, as the views show it. */
static GcalEvent *
occurrence (GcalEvent *master, const gchar *start, const gchar *end)
{
  g_autoptr (ECalComponent) component = e_cal_component_clone (gcal_event_get_component (master));
  ICalComponent *ical = e_cal_component_get_icalcomponent (component);
  ICalTime *rid = i_cal_time_new_from_string (start);
  i_cal_component_add_property (ical, i_cal_property_new_recurrenceid (rid));
  i_cal_component_set_dtstart (ical, rid);
  g_object_unref (rid);
  ICalTime *until = i_cal_time_new_from_string (end);
  i_cal_component_set_dtend (ical, until);
  g_object_unref (until);
  g_autoptr (GError) error = NULL;
  GcalEvent *event = gcal_event_new (gcal_event_get_calendar (master), component, &error);
  g_assert_no_error (error);
  return event;
}

/* My PARTSTAT in the stored copy under @key. */
static ICalParameterPartstat
stored_reply (Fixture *f, const gchar *key)
{
  ECalComponent *component = g_hash_table_lookup (f->backend->events, key);
  g_assert_nonnull (component);
  ICalComponent *ical = e_cal_component_get_icalcomponent (component);
  for (ICalProperty *prop = i_cal_component_get_first_property (ical, I_CAL_ATTENDEE_PROPERTY); prop;
       g_object_unref (prop), prop = i_cal_component_get_next_property (ical, I_CAL_ATTENDEE_PROPERTY))
    {
      if (!strstr (i_cal_property_get_attendee (prop), MY_ADDRESS))
        continue;
      ICalParameter *param = i_cal_property_get_first_parameter (prop, I_CAL_PARTSTAT_PARAMETER);
      ICalParameterPartstat partstat = param ? i_cal_parameter_get_partstat (param) : I_CAL_PARTSTAT_NEEDSACTION;
      g_clear_object (&param);
      g_object_unref (prop);
      return partstat;
    }
  g_assert_not_reached ();
}

static gboolean
active (Fixture *f, const gchar *name)
{
  return gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (child (f, name)));
}

/* Which of the three is selected: "accept_button", "maybe_button", "decline_button" or NULL. */
static const gchar *
selected (Fixture *f)
{
  const gchar *names[] = { "accept_button", "maybe_button", "decline_button" };
  const gchar *found = NULL;
  for (guint i = 0; i < G_N_ELEMENTS (names); i++)
    if (active (f, names[i]))
      {
        g_assert_null (found);
        found = names[i];
      }
  return found;
}

static void
click (Fixture *f, const gchar *name)
{
  g_signal_emit_by_name (child (f, name), "clicked");
}

/* Runs the main loop until nothing is pending and no button is waiting for a save. */
static void
settle (Fixture *f)
{
  gint64 deadline = g_get_monotonic_time () + 20 * G_TIME_SPAN_SECOND;
  while (g_main_context_pending (NULL) || (f->popover && !gtk_widget_get_sensitive (child (f, "accept_button"))))
    {
      g_assert_cmpint (g_get_monotonic_time (), <, deadline);
      g_main_context_iteration (NULL, FALSE);
      if (asked)
        return;
    }
}


/* The "You" row and the heading show @partstat, as if the event had it. */
static void
you_replied (Fixture *f, const gchar *partstat, const gchar *mark, const gchar *label)
{
  g_autofree gchar *body = g_strconcat (INVITE_WITH (partstat), NULL);
  g_autoptr (GcalEvent) expected = make_event (body);
  const gchar * const mine[] = { MY_ADDRESS, NULL };
  g_autoptr (GPtrArray) invitees = gcal_event_dup_invitees (expected, mine);
  g_autofree gchar *heading = gcal_invitees_dup_heading (invitees);
  g_assert_cmpstr (gtk_label_get_text (GTK_LABEL (child (f, "invitees_heading_label"))), ==, heading);

  g_autoptr (GPtrArray) list = rows (f);
  GtkWidget *you = NULL;
  for (guint i = 0; i < list->len; i++)
    if (find_label (g_ptr_array_index (list, i), "You"))
      you = g_ptr_array_index (list, i);
  g_assert_nonnull (you);
  g_assert_nonnull (find_label (you, mark));
  g_autofree gchar *error = gtk_test_accessible_check_property (GTK_ACCESSIBLE (you), GTK_ACCESSIBLE_PROPERTY_LABEL, label);
  if (error)
    g_error ("%s", error);
}

static void
reply_visible_rules (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);

  if (mode == 3)
    collection_backend = "webdav";
  if (mode == 4)
    resource_path = "/caldav/v2/team%40group.calendar.google.com/events";
  switch (mode)
    {
    case 1: /* You organize it. */
      build_invitation (f, "ORGANIZER;CN=Me:mailto:" MY_ADDRESS "\n"
                           "ATTENDEE;CN=Al;PARTSTAT=ACCEPTED:mailto:al@x.example\n"
                           "ATTENDEE;CN=Me;PARTSTAT=ACCEPTED:mailto:" MY_ADDRESS "\n");
      break;
    case 2: /* A read-only calendar. */
      {
        g_autoptr (GcalEvent) event = make_event (INVITE ("NEEDS-ACTION"));
        g_object_set_data (G_OBJECT (gcal_event_get_calendar (event)), "test-read-only", GINT_TO_POINTER (TRUE));
        build_with (f, g_steal_pointer (&event));
      }
      break;
    default: /* 0: deliverable; 3: an account that can't deliver replies; 4: a shared calendar. */
      build_invitation (f, INVITE ("NEEDS-ACTION"));
      break;
    }
  show (f);
  g_assert_cmpint (gtk_widget_get_visible (child (f, "reply_box")), ==, mode == 0);
  if (mode == 0)
    {
      g_assert_null (selected (f));
      g_assert_cmpstr (gtk_button_get_label (GTK_BUTTON (child (f, "accept_button"))), ==, "Accept");
      g_assert_cmpstr (gtk_button_get_label (GTK_BUTTON (child (f, "maybe_button"))), ==, "Maybe");
      g_assert_cmpstr (gtk_button_get_label (GTK_BUTTON (child (f, "decline_button"))), ==, "Decline");
    }
}

static void
reply_shows_current (Fixture *f, gconstpointer unused)
{
  build_invitation (f, INVITE ("TENTATIVE"));
  show (f);
  g_assert_cmpstr (selected (f), ==, "maybe_button");
}

/* A matching PARTSTAT still needs an answer when the organizer set RSVP=TRUE. */
static void
reply_pending_same_status_saves (Fixture *f, gconstpointer unused)
{
  build_invitation (f, INVITE ("ACCEPTED"));
  show (f);
  g_assert_cmpstr (selected (f), ==, "accept_button");

  click (f, "accept_button");
  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (stored_reply (f, SERIES_KEY), ==, I_CAL_PARTSTAT_ACCEPTED);
  g_assert_cmpstr (selected (f), ==, "accept_button");

  /* The completed answer is settled; a second click must not write again. */
  click (f, "accept_button");
  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 1);
}

static void
reply_accept_saves (Fixture *f, gconstpointer unused)
{
  build_invitation (f, INVITE ("NEEDS-ACTION"));
  show (f);
  click (f, "accept_button");
  g_assert_false (gtk_widget_get_sensitive (child (f, "accept_button")));
  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (stored_reply (f, SERIES_KEY), ==, I_CAL_PARTSTAT_ACCEPTED);
  g_assert_cmpstr (selected (f), ==, "accept_button");
  g_assert_true (gtk_widget_get_sensitive (child (f, "decline_button")));
  g_assert_cmpuint (presented->len, ==, 0);
  you_replied (f, "ACCEPTED", "✓", "You, Accepted");
  g_assert_null (asked);

  /* The same reply again does nothing. */
  click (f, "accept_button");
  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpstr (selected (f), ==, "accept_button");
}

static void
reply_recurring_asks (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalEvent) master = make_event ("RRULE:FREQ=WEEKLY;COUNT=4\n" INVITE ("ACCEPTED"));
  series_backend_put (f->backend, gcal_event_get_component (master));
  build_with (f, occurrence (master, "20261127T100000Z", "20261127T110000Z"));
  show (f);
  g_assert_cmpstr (selected (f), ==, "accept_button");

  click (f, "maybe_button");
  settle (f);
  g_assert_nonnull (asked);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  answer ("cancel");
  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_cmpstr (selected (f), ==, "accept_button");
  g_assert_true (gtk_widget_get_sensitive (child (f, "maybe_button")));

  click (f, "maybe_button");
  settle (f);
  answer ("this");
  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (f->backend->last_mod, ==, GCAL_RECURRENCE_MOD_THIS_ONLY);
  g_assert_cmpint (stored_reply (f, SERIES_KEY "20261127T100000Z"), ==, I_CAL_PARTSTAT_TENTATIVE);
  g_assert_cmpint (stored_reply (f, SERIES_KEY), ==, I_CAL_PARTSTAT_ACCEPTED);
  g_assert_cmpstr (selected (f), ==, "maybe_button");
  you_replied (f, "TENTATIVE", "?", "You, Maybe");
}

static void
reply_recurring_all (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalEvent) master = make_event ("RRULE:FREQ=WEEKLY;COUNT=4\n" INVITE ("NEEDS-ACTION"));
  series_backend_put (f->backend, gcal_event_get_component (master));
  build_with (f, occurrence (master, "20261127T100000Z", "20261127T110000Z"));
  show (f);
  click (f, "decline_button");
  settle (f);
  answer ("all");
  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (f->backend->last_mod, ==, GCAL_RECURRENCE_MOD_ALL);
  g_assert_cmpint (stored_reply (f, SERIES_KEY), ==, I_CAL_PARTSTAT_DECLINED);
  g_assert_cmpstr (selected (f), ==, "decline_button");
}

static void
reply_scope_dialog (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalEvent) master = make_event ("RRULE:FREQ=WEEKLY;COUNT=4\n" INVITE ("NEEDS-ACTION"));
  series_backend_put (f->backend, gcal_event_get_component (master));
  build_with (f, occurrence (master, "20261127T100000Z", "20261127T110000Z"));
  show (f);
  click (f, "accept_button");
  settle (f);
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG (asked);
  g_assert_nonnull (dialog);
  g_assert_cmpstr (adw_alert_dialog_get_response_label (dialog, "this"), ==, "_Only This Event");
  g_assert_cmpstr (adw_alert_dialog_get_response_label (dialog, "all"), ==, "_All Events");
  g_assert_cmpstr (adw_alert_dialog_get_response_label (dialog, "cancel"), ==, "_Cancel");
  g_assert_cmpstr (adw_alert_dialog_get_default_response (dialog), ==, "cancel");
  g_assert_cmpstr (adw_alert_dialog_get_close_response (dialog), ==, "cancel");
  /* Only these three. */
  g_assert_false (adw_alert_dialog_has_response (dialog, "all-future"));
  /* Other clicks wait for the answer. */
  click (f, "decline_button");
  settle (f);
  g_assert_cmpstr (selected (f), ==, "accept_button");
  answer ("cancel");
  settle (f);
  g_assert_null (selected (f));
  g_assert_cmpuint (f->backend->writes, ==, 0);
}

static void alert_is (Fixture *f, const gchar *heading, const gchar *body);

/* The detail closes before the scope question, and stays closed while the
 * reply proceeds. */
static void
reply_recurring_pops_down (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalEvent) master = make_event ("RRULE:FREQ=WEEKLY;COUNT=4\n" INVITE ("ACCEPTED"));
  series_backend_put (f->backend, gcal_event_get_component (master));
  build_with (f, occurrence (master, "20261127T100000Z", "20261127T110000Z"));
  show (f);

  scope_asked = FALSE;
  popover_popped_down_before_scope = FALSE;
  last_popped_down = NULL;
  popup_count = 0;

  click (f, "maybe_button");
  g_assert_true (scope_asked);
  /* The detail was closed before the scope question was asked. */
  g_assert_true (popover_popped_down_before_scope);
  g_assert_true (last_popped_down == GTK_POPOVER (f->popover));

  answer ("this");
  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  /* And it was not opened again while the reply proceeded. */
  g_assert_cmpuint (popup_count, ==, 0);
}

/* Waits until the fixture backend has seen @writes writes. Needed when the
 * popover has already been destroyed and settle()'s sensitivity check is gone. */
static void
settle_writes (Fixture *f, guint writes)
{
  gint64 deadline = g_get_monotonic_time () + 20 * G_TIME_SPAN_SECOND;

  while (f->backend->writes < writes)
    {
      g_assert_cmpint (g_get_monotonic_time (), <, deadline);
      g_main_context_iteration (NULL, FALSE);
    }
}

static void
settle_toast (void)
{
  gint64 deadline = g_get_monotonic_time () + 20 * G_TIME_SPAN_SECOND;

  while (!toast_message)
    {
      g_assert_cmpint (g_get_monotonic_time (), <, deadline);
      g_main_context_iteration (NULL, FALSE);
    }
}

/* Production connects GtkPopover::closed to unparent (and release) the detail.
 * The scope alert must then be asked on the surviving window, not on the
 * popover that the popdown just destroyed. */
static void
reply_recurring_closed_unparents (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalEvent) master = make_event ("RRULE:FREQ=WEEKLY;COUNT=4\n" INVITE ("ACCEPTED"));
  g_autoptr (GcalEvent) shown = NULL;

  series_backend_put (f->backend, gcal_event_get_component (master));
  shown = occurrence (master, "20261127T100000Z", "20261127T110000Z");
  build_in_gcal_window (f, g_steal_pointer (&shown));
  show (f);

  scope_asked = FALSE;
  scope_parent = NULL;
  scope_parent_has_window = FALSE;

  click (f, "maybe_button");

  /* The closed handler unparented the popover; it may be finalized now or on
   * the next idle, but the reply must never rely on it again. */
  if (f->popover)
    g_assert_null (gtk_widget_get_parent (f->popover));
  g_assert_true (scope_asked);
  g_assert_nonnull (scope_parent);
  g_assert_true (scope_parent_has_window);
  g_assert_true (scope_parent == f->window);

  answer ("this");
  settle_writes (f, 1);
  g_assert_cmpuint (f->backend->writes, ==, 1);
}

/* A failed decline after the detail is gone restores the meeting and the toast
 * is shown on the real GcalWindow. */
static void
reply_decline_failure_toasts_on_window (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalEvent) master = make_event ("RRULE:FREQ=WEEKLY;COUNT=4\n" INVITE ("NEEDS-ACTION"));
  g_autoptr (GcalEvent) shown = NULL;
  GcalTimeline *timeline = gcal_manager_get_timeline (test_manager);

  series_backend_put (f->backend, gcal_event_get_component (master));
  shown = occurrence (master, "20261127T100000Z", "20261127T110000Z");
  build_in_gcal_window (f, g_steal_pointer (&shown));
  show (f);
  f->backend->fail_at = 1;

  click (f, "decline_button");
  g_assert_nonnull (asked);
  answer ("all");
  g_assert_true (gcal_timeline_event_is_pending_declined (timeline, f->event));

  settle_toast ();
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_false (gcal_timeline_event_is_pending_declined (timeline, f->event));
  g_assert_nonnull (toast_message);
  g_assert_true (GCAL_IS_WINDOW (toast_window));
  g_assert_true (toast_window == GTK_WINDOW (f->window));
}

/* Declining hides the meeting at once. A save failure brings it back and says
 * so in a toast. */
static void
reply_decline_failure_clears_and_toasts (Fixture *f, gconstpointer unused)
{
  GcalTimeline *timeline = gcal_manager_get_timeline (test_manager);

  build_invitation (f, INVITE ("NEEDS-ACTION"));
  show (f);
  f->backend->fail_at = 1;

  click (f, "decline_button");
  g_assert_true (gcal_timeline_event_is_pending_declined (timeline, f->event));

  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_false (gcal_timeline_event_is_pending_declined (timeline, f->event));
  g_assert_cmpstr (toast_message, ==,
                   "Your reply wasn’t sent. The meeting is back on your calendar.");
  alert_is (f, "Reply Not Saved",
            "Your reply couldn’t be saved, so the organizer wasn’t told. Try again later.");
}

/* Accepting is not declining: no suppression and no "meeting is back" toast. */
static void
reply_accept_failure_does_not_toast (Fixture *f, gconstpointer unused)
{
  GcalTimeline *timeline = gcal_manager_get_timeline (test_manager);

  build_invitation (f, INVITE ("NEEDS-ACTION"));
  show (f);
  f->backend->fail_at = 1;

  click (f, "accept_button");
  g_assert_false (gcal_timeline_event_is_pending_declined (timeline, f->event));

  settle (f);
  g_assert_false (gcal_timeline_event_is_pending_declined (timeline, f->event));
  g_assert_null (toast_message);
}

static GtkWidget *find_by_buildable_id (GtkWidget *widget, const gchar *id);

/* Declining and succeeding keeps the meeting suppressed until EDS delivers the
 * updated component, and reopening a popover before EDS catches up already
 * reflects the optimistic reply. */
static void
reply_optimistic_persists_until_reconciled (Fixture *f, gconstpointer unused)
{
  GcalTimeline *timeline = gcal_manager_get_timeline (test_manager);
  GtkWidget *reopened;

  build_invitation (f, INVITE ("NEEDS-ACTION"));
  show (f);

  click (f, "decline_button");
  g_assert_true (gcal_timeline_event_is_pending_declined (timeline, f->event));

  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_true (gcal_timeline_event_is_pending_declined (timeline, f->event));
  g_assert_cmpint (gcal_timeline_get_effective_reply (timeline, f->event), ==, GCAL_EVENT_ATTENDEE_PART_DECLINED);

  /* A newly opened popover for the same (not-yet-refreshed) GcalEvent shows Declined. */
  reopened = g_object_ref_sink (gcal_event_popover_new (f->event));
  GtkWidget *decline_btn = find_by_buildable_id (reopened, "decline_button");
  g_assert_nonnull (decline_btn);
  g_assert_true (gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (decline_btn)));
  g_object_unref (reopened);
}

static GtkWidget *
find_button_with_label (GtkWidget   *widget,
                        const gchar *label)
{
  if (GTK_IS_BUTTON (widget) &&
      g_strcmp0 (gtk_button_get_label (GTK_BUTTON (widget)), label) == 0)
    return widget;

  for (GtkWidget *w = gtk_widget_get_first_child (widget); w; w = gtk_widget_get_next_sibling (w))
    {
      GtkWidget *found = find_button_with_label (w, label);
      if (found)
        return found;
    }

  return NULL;
}

static void
inbox_button_badge_and_inline_reply (Fixture *f, gconstpointer unused)
{
  GcalTimeline *timeline = gcal_manager_get_timeline (test_manager);
  g_autoptr (GDateTime) now = g_date_time_new_utc (2026, 11, 19, 12, 0, 0);
  g_autoptr (GListStore) store = g_list_store_new (GCAL_TYPE_EVENT);
  g_autoptr (GcalInvitationInbox) inbox = NULL;
  GtkWidget *button;
  GtkWidget *badge;
  GtkWidget *listbox;
  GtkWidget *accept_btn;

  build_invitation (f, INVITE ("NEEDS-ACTION"));
  g_list_store_append (store, f->event);
  inbox = gcal_invitation_inbox_new_for_model (G_LIST_MODEL (store), timeline, now);

  button = g_object_ref_sink (gcal_inbox_button_new ());
  gcal_inbox_button_set_inbox (GCAL_INBOX_BUTTON (button), inbox);

  badge = find_by_buildable_id (button, "badge_label");
  g_assert_nonnull (badge);
  g_assert_true (gtk_widget_get_visible (badge));
  g_assert_cmpstr (gtk_label_get_text (GTK_LABEL (badge)), ==, "1");

  listbox = find_by_buildable_id (GTK_WIDGET (gtk_menu_button_get_popover (GTK_MENU_BUTTON (find_by_buildable_id (button, "menu_button")))),
                                  "invitations_listbox");
  g_assert_nonnull (listbox);
  accept_btn = find_button_with_label (listbox, "Accept");
  g_assert_nonnull (accept_btn);

  g_signal_emit_by_name (accept_btn, "clicked");
  /* Immediately disappears from the Inbox via optimistic reply. */
  g_assert_cmpuint (gcal_invitation_inbox_get_pending_count (inbox), ==, 0);
  g_assert_false (gtk_widget_get_visible (badge));

  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (stored_reply (f, SERIES_KEY), ==, I_CAL_PARTSTAT_ACCEPTED);

  g_object_unref (button);
}

static void
alert_is (Fixture *f, const gchar *heading, const gchar *body)
{
  g_assert_cmpuint (presented->len, ==, 1);
  AdwAlertDialog *alert = g_ptr_array_index (presented, 0);
  g_assert_true (ADW_IS_ALERT_DIALOG (alert));
  g_assert_cmpstr (adw_alert_dialog_get_heading (alert), ==, heading);
  g_assert_cmpstr (adw_alert_dialog_get_body (alert), ==, body);
}

static void
reply_failure_restores (Fixture *f, gconstpointer unused)
{
  build_invitation (f, INVITE ("TENTATIVE"));
  show (f);
  f->backend->fail_at = 1;
  click (f, "accept_button");
  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpstr (selected (f), ==, "maybe_button");
  g_assert_true (gtk_widget_get_sensitive (child (f, "accept_button")));
  you_replied (f, "TENTATIVE", "?", "You, Maybe");
  g_assert_true (g_ptr_array_index (presented_on, 0) == f->popover);
  alert_is (f, "Reply Not Saved", "Your reply couldn’t be saved, so the organizer wasn’t told. Try again later.");
}

static void
reply_failure_restores_none (Fixture *f, gconstpointer unused)
{
  build_invitation (f, INVITE ("NEEDS-ACTION"));
  show (f);
  f->backend->fail_at = 1;
  click (f, "decline_button");
  settle (f);
  g_assert_null (selected (f));
  alert_is (f, "Reply Not Saved", "Your reply couldn’t be saved, so the organizer wasn’t told. Try again later.");
}

static void
reply_partly_saved (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalEvent) master = make_event ("RRULE:FREQ=WEEKLY;COUNT=4\n" INVITE ("NEEDS-ACTION"));
  series_backend_put (f->backend, gcal_event_get_component (master));
  g_autoptr (ECalComponent) moved = e_cal_component_new_from_string (
    "BEGIN:VEVENT\nUID:pop@example\nDTSTAMP:20261101T000000Z\n"
    "RECURRENCE-ID:20261204T100000Z\nDTSTART:20261204T110000Z\nDTEND:20261204T120000Z\n"
    "SUMMARY:Team sync\n" INVITE ("NEEDS-ACTION") "END:VEVENT\n");
  series_backend_put (f->backend, moved);
  build_with (f, occurrence (master, "20261127T100000Z", "20261127T110000Z"));
  show (f);
  f->backend->fail_at = 2;
  click (f, "accept_button");
  settle (f);
  answer ("all");
  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 2);
  /* The series was saved, so the shown event's reply is the new one. */
  g_assert_cmpstr (selected (f), ==, "accept_button");
  you_replied (f, "ACCEPTED", "✓", "You, Accepted");
  alert_is (f, "Reply Partly Saved", "Your reply was saved for some of these events, but not all. Try again to finish.");
}

static void
reply_while_saving_ignored (Fixture *f, gconstpointer unused)
{
  build_invitation (f, INVITE ("NEEDS-ACTION"));
  show (f);
  click (f, "accept_button");
  click (f, "decline_button");
  g_assert_cmpstr (selected (f), ==, "accept_button");
  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (stored_reply (f, SERIES_KEY), ==, I_CAL_PARTSTAT_ACCEPTED);
  g_assert_cmpstr (selected (f), ==, "accept_button");
}

/* Once the user clicked, the reply is saved even if the popover goes away. */
static void
reply_popover_destroyed (Fixture *f, gconstpointer unused)
{
  build_invitation (f, INVITE ("NEEDS-ACTION"));
  show (f);
  click (f, "accept_button");
  g_clear_pointer (&f->popover, gtk_widget_unparent);
  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (stored_reply (f, SERIES_KEY), ==, I_CAL_PARTSTAT_ACCEPTED);
  g_assert_cmpuint (presented->len, ==, 0);
}

/* Showing the scope question may hide the popover; the answer still counts. */
static void
reply_destroyed_while_asking (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalEvent) master = make_event ("RRULE:FREQ=WEEKLY;COUNT=4\n" INVITE ("NEEDS-ACTION"));
  series_backend_put (f->backend, gcal_event_get_component (master));
  build_with (f, occurrence (master, "20261127T100000Z", "20261127T110000Z"));
  show (f);
  click (f, "accept_button");
  settle (f);
  g_clear_pointer (&f->popover, gtk_widget_unparent);
  settle (f);
  answer ("this");
  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (stored_reply (f, SERIES_KEY "20261127T100000Z"), ==, I_CAL_PARTSTAT_ACCEPTED);
  g_assert_cmpuint (presented->len, ==, 0);
}

/* Cancelling the question after the popover went away writes nothing. */
static void
reply_cancel_after_destroyed (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalEvent) master = make_event ("RRULE:FREQ=WEEKLY;COUNT=4\n" INVITE ("NEEDS-ACTION"));
  series_backend_put (f->backend, gcal_event_get_component (master));
  build_with (f, occurrence (master, "20261127T100000Z", "20261127T110000Z"));
  show (f);
  click (f, "accept_button");
  settle (f);
  g_clear_pointer (&f->popover, gtk_widget_unparent);
  answer ("cancel");
  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_cmpuint (presented->len, ==, 0);
}

/* A failure after the popover went away is told on the window. */
static void
reply_failure_after_destroyed (Fixture *f, gconstpointer unused)
{
  build_invitation (f, INVITE ("NEEDS-ACTION"));
  show (f);
  f->backend->fail_at = 1;
  click (f, "accept_button");
  g_clear_pointer (&f->popover, gtk_widget_unparent);
  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  alert_is (f, "Reply Not Saved", "Your reply couldn’t be saved, so the organizer wasn’t told. Try again later.");
  g_assert_true (g_ptr_array_index (presented_on, 0) == f->window);
}

/* With the window gone too there is nobody to tell, and nothing goes wrong. */
static void
reply_window_destroyed (Fixture *f, gconstpointer unused)
{
  build_invitation (f, INVITE ("NEEDS-ACTION"));
  show (f);
  f->backend->fail_at = 1;
  click (f, "accept_button");
  g_clear_pointer (&f->popover, gtk_widget_unparent);
  g_clear_pointer ((GtkWindow **) &f->window, gtk_window_destroy);
  settle (f);
  /* Destroying the window cancelled it before anything was written. */
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_cmpint (stored_reply (f, SERIES_KEY), ==, I_CAL_PARTSTAT_NEEDSACTION);
  g_assert_cmpuint (presented->len, ==, 0);
}

/* The window goes while the scope question is open: it is answered with
 * Cancel, nothing is written and nothing is left behind. */
static void
reply_window_destroyed_while_asking (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalEvent) master = make_event ("RRULE:FREQ=WEEKLY;COUNT=4\n" INVITE ("NEEDS-ACTION"));
  series_backend_put (f->backend, gcal_event_get_component (master));
  build_with (f, occurrence (master, "20261127T100000Z", "20261127T110000Z"));
  show (f);
  click (f, "accept_button");
  settle (f);
  g_assert_nonnull (asked);
  /* The event widget unparents its popover when the window goes. */
  g_clear_pointer (&f->popover, gtk_widget_unparent);
  g_clear_pointer ((GtkWindow **) &f->window, gtk_window_destroy);
  settle (f);
  g_assert_null (asked);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_cmpuint (presented->len, ==, 0);
  /* Nobody holds the shown event any more: the reply operation was freed. */
  g_assert_cmpuint (G_OBJECT (f->event)->ref_count, ==, 1);
}

/* With All Events, the shown occurrence is the stored exception whose write
 * failed: after a re-read it shows what is stored, not the new reply. */
static void
reply_partly_saved_shown_exception (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalEvent) master = make_event ("RRULE:FREQ=WEEKLY;COUNT=4\n" INVITE ("NEEDS-ACTION"));
  series_backend_put (f->backend, gcal_event_get_component (master));
  g_autoptr (ECalComponent) moved = e_cal_component_new_from_string (
    "BEGIN:VEVENT\nUID:pop@example\nDTSTAMP:20261101T000000Z\n"
    "RECURRENCE-ID:20261204T100000Z\nDTSTART:20261204T110000Z\nDTEND:20261204T120000Z\n"
    "SUMMARY:Team sync\n" INVITE ("NEEDS-ACTION") "END:VEVENT\n");
  series_backend_put (f->backend, moved);
  g_autoptr (GError) error = NULL;
  build_with (f, gcal_event_new (gcal_event_get_calendar (master), moved, &error));
  g_assert_no_error (error);
  show (f);
  f->backend->fail_at = 2;
  click (f, "accept_button");
  settle (f);
  answer ("all");
  settle (f);
  g_assert_cmpuint (f->backend->writes, ==, 2);
  g_assert_cmpint (stored_reply (f, SERIES_KEY), ==, I_CAL_PARTSTAT_ACCEPTED);
  g_assert_cmpint (stored_reply (f, SERIES_KEY "20261204T100000Z"), ==, I_CAL_PARTSTAT_NEEDSACTION);
  g_assert_null (selected (f));
  you_replied (f, "NEEDS-ACTION", "•", "You, No reply");
  alert_is (f, "Reply Partly Saved", "Your reply was saved for some of these events, but not all. Try again to finish.");
}

/* The clicked button goes insensitive while saving; focus stays in the row. */
static void
reply_keeps_focus (Fixture *f, gconstpointer unused)
{
  build_invitation (f, INVITE ("NEEDS-ACTION"));
  show (f);
  GtkWidget *accept = child (f, "accept_button");
  gtk_widget_grab_focus (accept);
  g_assert_true (gtk_widget_is_focus (accept));
  click (f, "accept_button");
  g_assert_false (gtk_widget_get_sensitive (accept));
  GtkWidget *focus = gtk_root_get_focus (GTK_ROOT (f->window));
  g_assert_nonnull (focus);
  g_assert_true (focus == child (f, "reply_box") || gtk_widget_is_ancestor (focus, child (f, "reply_box")));
  settle (f);
  g_assert_true (gtk_widget_is_focus (accept));
}

/* Everything at once stays a sensible popover: nine invitees expanded, long
 * notes, Join and the reply row. */
static void
full_popover_bounded (Fixture *f, gconstpointer unused)
{
  g_autoptr (GString) body = g_string_new (NULL);
  g_autofree gchar *people = attendees (9);
  g_string_append (body, people);
  g_string_append (body, "ATTENDEE;CN=Me;PARTSTAT=NEEDS-ACTION:mailto:" MY_ADDRESS "\n");
  g_string_append (body, "DESCRIPTION:Join: https://meet.google.com/abc-defg-hij\\n");
  for (guint i = 0; i < 60; i++)
    g_string_append (body, "A long line of agenda notes that goes on and on about the quarterly plan\\n");
  g_string_append (body, "\n");
  build_invitation (f, body->str);
  show (f);
  g_signal_emit_by_name (child (f, "show_all_button"), "clicked");
  wait_for_paints (f->popover, 2);
  g_assert_true (gtk_widget_get_visible (child (f, "reply_box")));
  g_assert_true (gtk_widget_get_visible (child (f, "description_scrolled_window")));
  g_assert_true (gtk_widget_get_visible (child (f, "meetings_box")));

  GtkWidget *content = gtk_popover_get_child (GTK_POPOVER (f->popover));
  gint width = 0;
  gint natural = 0;
  /* At its natural width, which the clamp keeps at 400 px or less. */
  gtk_widget_measure (content, GTK_ORIENTATION_HORIZONTAL, -1, NULL, &width, NULL, NULL);
  g_assert_cmpint (width, >, 0);
  g_assert_cmpint (width, <=, 400);
  gtk_widget_measure (content, GTK_ORIENTATION_VERTICAL, width, NULL, &natural, NULL, NULL);
  g_test_message ("full popover: %d px tall at %d px", natural, width);
  g_assert_cmpint (natural, <=, 640);
}

static void
location_markup_is_not_injected (Fixture *f, gconstpointer unused)
{
  /* Untrusted ICAL LOCATION: the value must be shown literally and the
   * non-http scheme must not become a Join action. */
  build (f, "LOCATION:x:\"><a href=\"https://attacker.example/\">Join meeting</a>\n");
  show (f);
  const gchar *text = gtk_label_get_text (GTK_LABEL (child (f, "location_label")));
  g_assert_nonnull (strstr (text, "<a href"));
  g_assert_nonnull (strstr (text, "Join meeting</a>"));
  g_assert_false (gtk_widget_get_visible (child (f, "meetings_box")));
}

static void
http_location_is_a_link (Fixture *f, gconstpointer unused)
{
  build (f, "LOCATION:https://example.org/meet\n");
  show (f);
  const gchar *text = gtk_label_get_text (GTK_LABEL (child (f, "location_label")));
  g_assert_cmpstr (text, ==, "https://example.org/meet");
  g_assert_true (gtk_widget_get_visible (child (f, "meetings_box")));
}

static void
join_failure_is_reported (Fixture *f, gconstpointer unused)
{
  build (f, "DESCRIPTION:Join at https://zoom.us/j/123456789\n");
  show (f);
  GtkWidget *list = child (f, "meetings_listbox");
  GtkWidget *row = gtk_widget_get_first_child (list);
  g_assert_nonnull (row);
  g_assert_null (asked);

  g_signal_emit_by_name (row, "join-meeting", "https://zoom.us/j/123456789");
  while (g_main_context_iteration (NULL, FALSE))
    ;

  g_assert_nonnull (asked);
  g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (asked)),
                   ==, "Could Not Open the Link");
  answer ("close");
}

static GtkWidget *
find_button_with_icon (GtkWidget   *widget,
                       const gchar *icon_name)
{
  if (GTK_IS_BUTTON (widget) &&
      g_strcmp0 (gtk_button_get_icon_name (GTK_BUTTON (widget)), icon_name) == 0)
    return widget;

  for (GtkWidget *w = gtk_widget_get_first_child (widget); w; w = gtk_widget_get_next_sibling (w))
    {
      GtkWidget *found = find_button_with_icon (w, icon_name);
      if (found)
        return found;
    }

  return NULL;
}

static void
map_button_escapes_location_uri (Fixture *f, gconstpointer unused)
{
  GtkWidget *map_button;

  build (f, "LOCATION:123 Main St, Room #4 & Cafe\n");
  show (f);

  map_button = find_button_with_icon (child (f, "location_box"), "map-symbolic");
  g_assert_nonnull (map_button);

  g_signal_emit_by_name (map_button, "clicked");
  while (g_main_context_iteration (NULL, FALSE))
    ;

  g_assert_nonnull (launched_uri);
  g_assert_true (g_str_has_prefix (launched_uri, "maps:q="));
  g_assert_true (g_uri_is_valid (launched_uri, G_URI_FLAGS_NONE, NULL));
  g_assert_nonnull (strstr (launched_uri, "%20"));
  g_assert_nonnull (strstr (launched_uri, "%23"));
  g_assert_nonnull (strstr (launched_uri, "%26"));
  if (asked)
    answer ("close");
}

static void
duplicate_location_join_row_deduplicated (Fixture *f, gconstpointer unused)
{
  GtkWidget *list;
  guint count = 0;

  build (f, "LOCATION:https://zoom.us/j/123456789\n"
            "DESCRIPTION:Join at https://zoom.us/j/123456789\n");
  show (f);

  list = child (f, "meetings_listbox");
  for (GtkWidget *row = gtk_widget_get_first_child (list); row; row = gtk_widget_get_next_sibling (row))
    count++;

  g_assert_cmpuint (count, ==, 1);
}

static void
uri_launch_dismissed_shows_no_alert (Fixture *f, gconstpointer unused)
{
  GtkWidget *list;
  GtkWidget *row;

  uri_launch_dismissed = TRUE;
  build (f, "DESCRIPTION:Join at https://zoom.us/j/123456789\n");
  show (f);

  list = child (f, "meetings_listbox");
  row = gtk_widget_get_first_child (list);
  g_assert_nonnull (row);
  g_assert_null (asked);

  g_signal_emit_by_name (row, "join-meeting", "https://zoom.us/j/123456789");
  while (g_main_context_iteration (NULL, FALSE))
    ;

  g_assert_null (asked);
}

static GtkWidget *
find_by_buildable_id (GtkWidget  *widget,
                      const gchar *id)
{
  GtkWidget *child;

  if (g_strcmp0 (gtk_buildable_get_buildable_id (GTK_BUILDABLE (widget)), id) == 0)
    return widget;

  for (child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *found = find_by_buildable_id (child, id);

      if (found)
        return found;
    }

  return NULL;
}

static void
export_releases_the_file_dialog (Fixture *f, gconstpointer unused)
{
  GtkWidget *button;

  build (f, "ORGANIZER;CN=Olive Organizer:mailto:olive@org.example\n"
            "ATTENDEE;CN=Me;PARTSTAT=ACCEPTED:mailto:" MY_ADDRESS "\n");

  button = find_by_buildable_id (f->popover, "ics_export_button");
  g_assert_nonnull (button);

  export_dialog_created = FALSE;
  capture_export_dialog = TRUE;
  g_signal_emit_by_name (button, "clicked");
  capture_export_dialog = FALSE;

  g_assert_true (export_dialog_created);
  g_assert_null (export_dialog);
}

/* #29 R12: the window's missing-event opens. Each retry timer is recorded
 * as it is scheduled, by either GLib entry point. */
static gboolean record_open_timers;
static guint open_timers[8], n_open_timers;
static void
record_open_timer (guint id)
{
  if (!record_open_timers)
    return;
  g_assert_cmpuint (n_open_timers, <, G_N_ELEMENTS (open_timers));
  open_timers[n_open_timers++] = id;
}
guint __real_g_timeout_add_seconds (guint, GSourceFunc, gpointer);
guint
__wrap_g_timeout_add_seconds (guint seconds, GSourceFunc callback, gpointer data)
{
  guint id = __real_g_timeout_add_seconds (seconds, callback, data);
  record_open_timer (id);
  return id;
}
guint __real_g_timeout_add_seconds_full (gint, guint, GSourceFunc, gpointer, GDestroyNotify);
guint
__wrap_g_timeout_add_seconds_full (gint priority, guint seconds, GSourceFunc callback, gpointer data, GDestroyNotify notify)
{
  guint id = __real_g_timeout_add_seconds_full (priority, seconds, callback, data, notify);
  record_open_timer (id);
  return id;
}
static guint
live_open_timers (void)
{
  guint live = 0;
  for (guint i = 0; i < n_open_timers; i++)
    live += g_main_context_find_source_by_id (NULL, open_timers[i]) != NULL;
  return live;
}

/* An open of an event not loaded yet retries on a timer. A later open
 * replaces a pending one, and no timer outlives the window: each would run on
 * the freed window. @data: how many opens before the window is closed. */
static void
window_open_timers_end_with_window (Fixture *f, gconstpointer data)
{
  guint opens = GPOINTER_TO_UINT (data);
  g_autoptr (GDateTime) now = g_date_time_new_now_local ();
  GtkWidget *window = g_object_new (GCAL_TYPE_WINDOW, "active-date", now, NULL);
  gpointer weak_window = window;
  g_object_add_weak_pointer (G_OBJECT (window), &weak_window);
  n_open_timers = 0;
  record_open_timers = TRUE;
  for (guint i = 0; i < opens; i++)
    {
      g_autofree char *uuid = g_strdup_printf ("missing-source:event-%u", i);
      gcal_window_open_event_by_uuid (GCAL_WINDOW (window), uuid);
    }
  record_open_timers = FALSE;
  g_assert_cmpuint (n_open_timers, ==, opens);
  guint pending = live_open_timers ();
  gtk_window_destroy (GTK_WINDOW (window));
  g_assert_null (weak_window);
  g_assert_cmpuint (live_open_timers (), ==, 0);
  /* Only the latest open was still waiting. */
  g_assert_cmpuint (pending, ==, 1);
}

/* An event widget against an edge of a maximized window, as in the first or
 * last column or the top row of a view, opens its detail through the
 * production preview path. The popover (at least 250 px wide, centred above
 * the event) does not fit where it is first placed. It must stay open, and the
 * event widget places it inside the window itself: a compositor that shrinks
 * it below its minimum size instead of sliding it (weston) makes GTK pop it
 * down at once (#62). Also a multi-day bar clicked near its start (the arrow
 * is re-pointed at the click), right-to-left text, and a window narrower than
 * the popover, which is then centred on the window. */
typedef struct
{
  GtkAlign halign;
  GtkAlign valign;
  gint window_width;  /* 0: maximized */
  gboolean rtl;
  gboolean multiday;
} Edge;

static const Edge edge_left = { GTK_ALIGN_START, GTK_ALIGN_CENTER };
static const Edge edge_right = { GTK_ALIGN_END, GTK_ALIGN_CENTER };
static const Edge edge_top = { GTK_ALIGN_CENTER, GTK_ALIGN_START };
static const Edge edge_top_left = { GTK_ALIGN_START, GTK_ALIGN_START };
/* END is the left edge in right-to-left text. */
static const Edge edge_left_rtl = { GTK_ALIGN_END, GTK_ALIGN_CENTER, 0, TRUE };
static const Edge edge_multiday_left = { GTK_ALIGN_START, GTK_ALIGN_CENTER, 0, FALSE, TRUE };
static const Edge edge_narrow_window = { GTK_ALIGN_START, GTK_ALIGN_CENTER, 360 };

/* Headless weston has no seat. An auto-hiding popover grabs the seat when
 * shown, and GDK then fails a critical on ungrabbing NULL when it closes, which
 * hides why it closed. Without a seat there is no input to auto-hide on, so
 * the edge cases make the event widget's popover non-auto-hiding there. */
static gboolean edge_without_seat;

GtkWidget *__real_gcal_event_popover_new (GcalEvent *event);
GtkWidget *__wrap_gcal_event_popover_new (GcalEvent *event);
GtkWidget *
__wrap_gcal_event_popover_new (GcalEvent *event)
{
  GtkWidget *popover = __real_gcal_event_popover_new (event);

  if (edge_without_seat)
    gtk_popover_set_autohide (GTK_POPOVER (popover), FALSE);
  return popover;
}

static void
on_edge_preview_closed (GcalEventWidget        *widget,
                        GcalEventPreviewAction  action,
                        gpointer                user_data)
{
  gboolean *closed = user_data;
  *closed = TRUE;
}

static GtkWidget *
find_event_popover (GtkWidget *parent)
{
  for (GtkWidget *child = gtk_widget_get_first_child (parent); child; child = gtk_widget_get_next_sibling (child))
    if (GCAL_IS_EVENT_POPOVER (child))
      return child;
  return NULL;
}

/* Runs the main loop until @done or @ms milliseconds have passed. */
static void
iterate_until (gboolean (*done) (gpointer), gpointer data, guint ms)
{
  gint64 end = g_get_monotonic_time () + ms * G_TIME_SPAN_MILLISECOND;

  while ((!done || !done (data)) && g_get_monotonic_time () < end)
    {
      if (!g_main_context_iteration (NULL, FALSE))
        g_usleep (5 * G_TIME_SPAN_MILLISECOND);
    }
}

static gboolean
window_ready (gpointer data)
{
  GtkWidget *window = data;
  return gtk_widget_get_mapped (window) && gtk_widget_get_width (window) > 0 &&
         (!gtk_window_is_maximized (GTK_WINDOW (window)) || gtk_widget_get_width (window) > 800);
}

static gboolean
window_maximized (gpointer data)
{
  return window_ready (data) && gtk_window_is_maximized (GTK_WINDOW (data));
}

static gboolean
widget_mapped (gpointer data)
{
  return gtk_widget_get_mapped (data);
}

static gboolean *edge_closed;

static void
on_edge_activate (GtkWidget *widget, gpointer unused)
{
  gcal_event_widget_show_preview (GCAL_EVENT_WIDGET (widget), on_edge_preview_closed, edge_closed);
}

/* Clicks a multi-day bar at @x, as a pointer release does. */
static void
release_click_at (GtkWidget *widget, gdouble x)
{
  g_autoptr (GListModel) controllers = gtk_widget_observe_controllers (widget);

  for (guint i = 0; i < g_list_model_get_n_items (controllers); i++)
    {
      g_autoptr (GObject) controller = g_list_model_get_item (controllers, i);

      if (GTK_IS_GESTURE_CLICK (controller))
        {
          g_signal_emit_by_name (controller, "released", 1, x, 12.0);
          return;
        }
    }
  g_assert_not_reached ();
}

static void
edge_popover_stays_open (Fixture *f, gconstpointer data)
{
  const Edge *edge = data;
  g_autoptr (GcalEvent) event = NULL;
  graphene_point_t corner, start, end;
  graphene_rect_t bounds;
  GdkRectangle rect;
  gboolean closed = FALSE;
  GtkWidget *widget;
  GtkWidget *popover;
  gint width_request;
  gint root_width;
  gint width;
  gint dx;
  gint dy;
  gdouble center;
  gdouble left;

#ifdef GDK_WINDOWING_WAYLAND
  if (!GDK_IS_WAYLAND_DISPLAY (gdk_display_get_default ()))
#endif
    {
      g_test_skip ("Popup placement is the Wayland compositor's; run in the wayland-popover CI job");
      return;
    }

  if (edge->rtl)
    gtk_widget_set_default_direction (GTK_TEXT_DIR_RTL);

  event = make_event ("");
  if (edge->multiday)
    {
      g_autoptr (GDateTime) end_date = g_date_time_new_utc (2026, 11, 22, 11, 0, 0);
      gcal_event_set_date_end (event, end_date);
      g_assert_true (gcal_event_is_multiday (event));
    }
  widget = gcal_event_widget_new (event);
  gtk_widget_set_size_request (widget, edge->multiday ? 600 : 120, 24);
  gtk_widget_set_halign (widget, edge->halign);
  gtk_widget_set_valign (widget, edge->valign);

  f->window = gtk_window_new ();
  gtk_window_set_child (GTK_WINDOW (f->window), widget);
  if (edge->window_width)
    {
      gtk_window_set_default_size (GTK_WINDOW (f->window), edge->window_width, 600);
      gtk_window_present (GTK_WINDOW (f->window));
      iterate_until (window_ready, f->window, 5000);
      g_assert_cmpint (gtk_widget_get_width (f->window), <, 416);
    }
  else
    {
      gtk_window_maximize (GTK_WINDOW (f->window));
      gtk_window_present (GTK_WINDOW (f->window));
      iterate_until (window_maximized, f->window, 5000);
      /* Otherwise the edge is not the screen's and the case proves nothing. */
      g_assert_true (gtk_window_is_maximized (GTK_WINDOW (f->window)));
    }
  root_width = gtk_widget_get_width (f->window);

  edge_without_seat = gdk_display_get_default_seat (gtk_widget_get_display (f->window)) == NULL;
  if (edge_without_seat)
    g_test_message ("The display has no seat: the popover does not auto-hide");
  if (edge->multiday)
    {
      edge_closed = &closed;
      g_signal_connect (widget, "activate", G_CALLBACK (on_edge_activate), NULL);
      release_click_at (widget, 10);
    }
  else
    {
      gcal_event_widget_show_preview (GCAL_EVENT_WIDGET (widget), on_edge_preview_closed, &closed);
    }
  edge_without_seat = FALSE;
  popover = find_event_popover (widget);
  g_assert_nonnull (popover);
  g_object_add_weak_pointer (G_OBJECT (popover), (gpointer *) &popover);

  /* Where the event widget placed it: the box (contents, at least the
   * popover's width request) centred on the anchor, moved by the offset. */
  g_assert_true (gtk_popover_get_pointing_to (GTK_POPOVER (popover), &rect) == edge->multiday);
  corner = GRAPHENE_POINT_INIT (rect.x, rect.y);
  g_assert_true (gtk_widget_compute_point (widget, f->window, &corner, &start));
  corner = GRAPHENE_POINT_INIT (rect.x + rect.width, rect.y + rect.height);
  g_assert_true (gtk_widget_compute_point (widget, f->window, &corner, &end));
  center = (start.x + end.x) / 2.0;
  gtk_widget_measure (gtk_widget_get_first_child (popover), GTK_ORIENTATION_HORIZONTAL, -1, NULL, &width, NULL, NULL);
  gtk_widget_get_size_request (popover, &width_request, NULL);
  width = MAX (width, width_request);
  gtk_popover_get_offset (GTK_POPOVER (popover), &dx, &dy);
  left = center + dx - width / 2.0;
  g_test_message ("window width %d, anchor centre %.0f, box %d, offset %d,%d",
                  root_width, center, width, dx, dy);
  if (edge->multiday)
    g_assert_cmpfloat_with_epsilon (center, 10, 1);
  if (width > root_width)
    {
      g_assert_cmpfloat_with_epsilon (center + dx, root_width / 2.0, 1);
    }
  else
    {
      g_assert_cmpfloat (left, >=, 0);
      g_assert_cmpfloat (left + width, <=, root_width);
    }

  iterate_until (widget_mapped, popover, 5000);
  /* Let the compositor configure it and GTK lay it out at that size. */
  iterate_until (NULL, NULL, 1000);

  g_assert_true (gtk_widget_compute_bounds (widget, f->window, &bounds));
  g_test_message ("window %dx%d, event at %.0f,%.0f; popover %s, %dx%d",
                  gtk_widget_get_width (f->window), gtk_widget_get_height (f->window),
                  bounds.origin.x, bounds.origin.y,
                  popover && gtk_widget_get_mapped (popover) ? "mapped" : "not mapped",
                  popover ? gtk_widget_get_width (popover) : -1,
                  popover ? gtk_widget_get_height (popover) : -1);
  g_assert_false (closed);
  g_assert_nonnull (popover);
  g_assert_true (gtk_widget_get_mapped (popover));
  g_assert_cmpint (gtk_widget_get_width (popover), >=, 250);

  gtk_popover_popdown (GTK_POPOVER (popover));
  g_assert_true (closed);
  if (popover)
    g_object_remove_weak_pointer (G_OBJECT (popover), (gpointer *) &popover);
  edge_closed = NULL;
  gtk_widget_set_default_direction (GTK_TEXT_DIR_LTR);
}

int
main (int argc, char **argv)
{
  setlocale (LC_ALL, "C.UTF-8");
  g_setenv ("GTK_A11Y", "test", TRUE);
  gtk_test_init (&argc, &argv, NULL);
  adw_init ();
  g_object_set (gtk_settings_get_default (), "gtk-cursor-blink", FALSE, "gtk-enable-animations", FALSE, NULL);
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  g_test_add ("/event-popover/invitees-shown", Fixture, NULL, setup, invitees_shown, teardown);
  g_test_add ("/event-popover/releases-invitees", Fixture, NULL, setup, popover_releases_invitees, teardown);
  g_test_add ("/event-popover/export-releases-dialog", Fixture, NULL, setup, export_releases_the_file_dialog, teardown);  g_test_add ("/event-popover/no-invitees-hidden", Fixture, NULL, setup, no_invitees_hidden, teardown);
  g_test_add ("/event-popover/show-all", Fixture, NULL, setup, show_all, teardown);
  g_test_add ("/event-popover/many-invitees-bounded", Fixture, NULL, setup, many_invitees_bounded, teardown);
  g_test_add ("/event-popover/calendar-name", Fixture, NULL, setup, calendar_name, teardown);
  g_test_add ("/event-popover/no-notes-no-band", Fixture, NULL, setup, no_notes_no_band, teardown);
  g_test_add ("/event-popover/accessible-labels", Fixture, NULL, setup, accessible_labels, teardown);
  g_test_add ("/event-popover/organizer-without-entry", Fixture, NULL, setup, organizer_without_entry, teardown);
  g_test_add ("/event-popover/notes-heading", Fixture, NULL, setup, notes_heading, teardown);
  g_test_add ("/event-popover/no-notes-no-heading", Fixture, NULL, setup, no_notes_no_heading, teardown);
  g_test_add ("/event-popover/reply-visible-rules", Fixture, GUINT_TO_POINTER (0), setup, reply_visible_rules, teardown);
  g_test_add ("/event-popover/reply-hidden-organizer", Fixture, GUINT_TO_POINTER (1), setup, reply_visible_rules, teardown);
  g_test_add ("/event-popover/reply-hidden-read-only", Fixture, GUINT_TO_POINTER (2), setup, reply_visible_rules, teardown);
  g_test_add ("/event-popover/reply-hidden-cannot-deliver", Fixture, GUINT_TO_POINTER (3), setup, reply_visible_rules, teardown);
  g_test_add ("/event-popover/reply-hidden-shared-calendar", Fixture, GUINT_TO_POINTER (4), setup, reply_visible_rules, teardown);
  g_test_add ("/event-popover/reply-partly-saved-shown-exception", Fixture, NULL, setup, reply_partly_saved_shown_exception, teardown);
  g_test_add ("/event-popover/reply-keeps-focus", Fixture, NULL, setup, reply_keeps_focus, teardown);
  g_test_add ("/event-popover/reply-window-destroyed-while-asking", Fixture, NULL, setup, reply_window_destroyed_while_asking, teardown);
  g_test_add ("/event-popover/reply-shows-current", Fixture, NULL, setup, reply_shows_current, teardown);
  g_test_add ("/event-popover/reply-pending-same-status-saves", Fixture, NULL, setup, reply_pending_same_status_saves, teardown);
  g_test_add ("/event-popover/reply-accept-saves", Fixture, NULL, setup, reply_accept_saves, teardown);
  g_test_add ("/event-popover/reply-recurring-asks", Fixture, NULL, setup, reply_recurring_asks, teardown);
  g_test_add ("/event-popover/reply-recurring-all", Fixture, NULL, setup, reply_recurring_all, teardown);
  g_test_add ("/event-popover/reply-scope-dialog", Fixture, NULL, setup, reply_scope_dialog, teardown);
  g_test_add ("/event-popover/reply-recurring-pops-down", Fixture, NULL, setup, reply_recurring_pops_down, teardown);
  g_test_add ("/event-popover/reply-recurring-closed-unparents", Fixture, NULL, setup, reply_recurring_closed_unparents, teardown);
  g_test_add ("/event-popover/reply-decline-failure-toasts-on-window", Fixture, NULL, setup, reply_decline_failure_toasts_on_window, teardown);
  g_test_add ("/event-popover/reply-decline-failure-clears-and-toasts", Fixture, NULL, setup, reply_decline_failure_clears_and_toasts, teardown);
  g_test_add ("/event-popover/reply-accept-failure-does-not-toast", Fixture, NULL, setup, reply_accept_failure_does_not_toast, teardown);
  g_test_add ("/event-popover/reply-optimistic-persists-until-reconciled", Fixture, NULL, setup, reply_optimistic_persists_until_reconciled, teardown);
  g_test_add ("/event-popover/inbox-button-badge-and-inline-reply", Fixture, NULL, setup, inbox_button_badge_and_inline_reply, teardown);
  g_test_add ("/event-popover/reply-failure-restores", Fixture, NULL, setup, reply_failure_restores, teardown);
  g_test_add ("/event-popover/reply-failure-restores-none", Fixture, NULL, setup, reply_failure_restores_none, teardown);
  g_test_add ("/event-popover/reply-partly-saved", Fixture, NULL, setup, reply_partly_saved, teardown);
  g_test_add ("/event-popover/reply-while-saving-ignored", Fixture, NULL, setup, reply_while_saving_ignored, teardown);
  g_test_add ("/event-popover/reply-popover-destroyed", Fixture, NULL, setup, reply_popover_destroyed, teardown);
  g_test_add ("/event-popover/reply-destroyed-while-asking", Fixture, NULL, setup, reply_destroyed_while_asking, teardown);
  g_test_add ("/event-popover/reply-cancel-after-destroyed", Fixture, NULL, setup, reply_cancel_after_destroyed, teardown);
  g_test_add ("/event-popover/reply-failure-after-destroyed", Fixture, NULL, setup, reply_failure_after_destroyed, teardown);
  g_test_add ("/event-popover/reply-window-destroyed", Fixture, NULL, setup, reply_window_destroyed, teardown);
  g_test_add ("/event-popover/full-popover-bounded", Fixture, NULL, setup, full_popover_bounded, teardown);
  g_test_add ("/event-popover/location-markup-not-injected", Fixture, NULL, setup, location_markup_is_not_injected, teardown);
  g_test_add ("/event-popover/http-location-is-link", Fixture, NULL, setup, http_location_is_a_link, teardown);
  g_test_add ("/event-popover/join-failure-is-reported", Fixture, NULL, setup, join_failure_is_reported, teardown);
  g_test_add ("/event-popover/map-button-escapes-location-uri", Fixture, NULL, setup, map_button_escapes_location_uri, teardown);
  g_test_add ("/event-popover/duplicate-location-join-row-deduplicated", Fixture, NULL, setup, duplicate_location_join_row_deduplicated, teardown);
  g_test_add ("/event-popover/uri-launch-dismissed-shows-no-alert", Fixture, NULL, setup, uri_launch_dismissed_shows_no_alert, teardown);
  g_test_add ("/event-popover/window-open-timer-ends-with-window", Fixture, GUINT_TO_POINTER (1), setup, window_open_timers_end_with_window, teardown);
  g_test_add ("/event-popover/window-overlapping-opens-end-with-window", Fixture, GUINT_TO_POINTER (2), setup, window_open_timers_end_with_window, teardown);
  g_test_add ("/event-popover/edge-left-stays-open", Fixture, &edge_left, setup, edge_popover_stays_open, teardown);
  g_test_add ("/event-popover/edge-right-stays-open", Fixture, &edge_right, setup, edge_popover_stays_open, teardown);
  g_test_add ("/event-popover/edge-top-stays-open", Fixture, &edge_top, setup, edge_popover_stays_open, teardown);
  g_test_add ("/event-popover/edge-top-left-stays-open", Fixture, &edge_top_left, setup, edge_popover_stays_open, teardown);
  g_test_add ("/event-popover/edge-left-rtl-stays-open", Fixture, &edge_left_rtl, setup, edge_popover_stays_open, teardown);
  g_test_add ("/event-popover/edge-multiday-left-stays-open", Fixture, &edge_multiday_left, setup, edge_popover_stays_open, teardown);
  g_test_add ("/event-popover/edge-narrow-window-stays-open", Fixture, &edge_narrow_window, setup, edge_popover_stays_open, teardown);
  int status = g_test_run ();
  g_application_set_default (NULL);
  return status;
}
