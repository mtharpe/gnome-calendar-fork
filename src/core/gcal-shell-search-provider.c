/* gcal-shell-search-provider.c
 *
 * Copyright (C) 2015 Erick Pérez Castellanos <erick.red@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#define G_LOG_DOMAIN "GcalShellSearchProvider"

#include "gcal-shell-search-provider.h"
#include "gcal-shell-search-provider-generated.h"

#include "gcal-application.h"
#include "gcal-debug.h"
#include "gcal-event.h"
#include "gcal-timeline.h"
#include "gcal-timeline-subscriber.h"
#include "gcal-window.h"
#include "gcal-utils.h"

#include <libedataserver/libedataserver.h>

typedef struct
{
  GDBusMethodInvocation    *invocation;
  gchar                   **terms;
} PendingSearch;

struct _GcalShellSearchProvider
{
  GObject             parent;

  GcalShellSearchProvider2 *skel;

  PendingSearch      *pending_search;
  GListModel         *events;

  GDateTime          *range_start;
  GDateTime          *range_end;
  GcalTimeline       *timeline;
  GcalTimelineSubscriber *timeline_link;
};

static void          gcal_timeline_subscriber_interface_init     (GcalTimelineSubscriberInterface *iface);

G_DEFINE_TYPE_WITH_CODE (GcalShellSearchProvider, gcal_shell_search_provider, G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE (GCAL_TYPE_TIMELINE_SUBSCRIBER,
                                                gcal_timeline_subscriber_interface_init));

/*
 * The provider's subscription to its own timeline. A timeline keeps a strong
 * reference to each subscriber, and the provider owns its timeline, so the
 * provider cannot subscribe itself: that cycle kept every provider alive.
 * This link is what the timeline holds; it points back to the provider
 * without a reference, and the provider unsubscribes it when disposed.
 */

#define GCAL_TYPE_SHELL_SEARCH_TIMELINE_LINK (gcal_shell_search_timeline_link_get_type ())
G_DECLARE_FINAL_TYPE (GcalShellSearchTimelineLink, gcal_shell_search_timeline_link, GCAL, SHELL_SEARCH_TIMELINE_LINK, GObject)

struct _GcalShellSearchTimelineLink
{
  GObject             parent;

  GcalShellSearchProvider *provider; /* not owned */
};

static void          gcal_shell_search_timeline_link_subscriber_init (GcalTimelineSubscriberInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE (GcalShellSearchTimelineLink, gcal_shell_search_timeline_link, G_TYPE_OBJECT,
                               G_IMPLEMENT_INTERFACE (GCAL_TYPE_TIMELINE_SUBSCRIBER,
                                                      gcal_shell_search_timeline_link_subscriber_init));

static GcalRange*
gcal_shell_search_timeline_link_get_range (GcalTimelineSubscriber *subscriber)
{
  GcalShellSearchTimelineLink *self = GCAL_SHELL_SEARCH_TIMELINE_LINK (subscriber);
  g_autoptr (GDateTime) now = NULL;

  if (self->provider)
    return gcal_timeline_subscriber_get_range (GCAL_TIMELINE_SUBSCRIBER (self->provider));

  /* Not reached while subscribed; an empty range asks for nothing. */
  now = g_date_time_new_now_utc ();
  return gcal_range_new (now, now, GCAL_RANGE_DEFAULT);
}

static void
gcal_shell_search_timeline_link_set_model (GcalTimelineSubscriber *subscriber,
                                           GListModel             *model)
{
  GcalShellSearchTimelineLink *self = GCAL_SHELL_SEARCH_TIMELINE_LINK (subscriber);

  if (self->provider)
    GCAL_TIMELINE_SUBSCRIBER_GET_IFACE (self->provider)->set_model (GCAL_TIMELINE_SUBSCRIBER (self->provider), model);
}

static void
gcal_shell_search_timeline_link_subscriber_init (GcalTimelineSubscriberInterface *iface)
{
  iface->get_range = gcal_shell_search_timeline_link_get_range;
  iface->set_model = gcal_shell_search_timeline_link_set_model;
}

static void
gcal_shell_search_timeline_link_class_init (GcalShellSearchTimelineLinkClass *klass)
{
}

static void
gcal_shell_search_timeline_link_init (GcalShellSearchTimelineLink *self)
{
}


/*
 * Auxiliary methods
 */

GdkTexture*
paintable_to_texture (GdkPaintable *paintable)
{
  g_autoptr (GtkSnapshot) snapshot = NULL;
  g_autoptr (GskRenderNode) node = NULL;
  g_autoptr (GskRenderer) renderer = NULL;
  g_autoptr (GdkTexture) texture = NULL;
  g_autoptr (GError) error = NULL;
  graphene_rect_t viewport;

  snapshot = gtk_snapshot_new ();
  gdk_paintable_snapshot (paintable, snapshot,
                          gdk_paintable_get_intrinsic_width (paintable),
                          gdk_paintable_get_intrinsic_height (paintable));
  node = gtk_snapshot_free_to_node (g_steal_pointer (&snapshot));

  renderer = gsk_cairo_renderer_new ();
  gsk_renderer_realize (renderer, NULL, &error);
  if (error)
    {
      g_warning ("Couldn't realize Cairo renderer: %s", error->message);
      return NULL;
    }

  viewport = GRAPHENE_RECT_INIT (0, 0,
                                 gdk_paintable_get_intrinsic_width (paintable),
                                 gdk_paintable_get_intrinsic_height (paintable));
  texture = gsk_renderer_render_texture (renderer, node, &viewport);
  gsk_renderer_unrealize (renderer);

  return g_steal_pointer (&texture);
}

static void          on_timeline_completed_cb                    (GcalTimeline            *timeline,
                                                                  GParamSpec              *pspec,
                                                                  GcalShellSearchProvider *self);

static gint
sort_event_data (GcalEvent *a,
                 GcalEvent *b,
                 gpointer   user_data)
{
  const time_t *current_time = user_data;

  return gcal_event_compare_with_current (a, b, *current_time);
}

static void
maybe_update_range (GcalShellSearchProvider *self)
{
  g_autoptr (GDateTime) start = NULL;
  g_autoptr (GDateTime) end = NULL;
  g_autoptr (GDateTime) now = NULL;
  gboolean range_changed = FALSE;
  GcalContext *context;

  GCAL_ENTRY;

  context = gcal_application_get_context (GCAL_DEFAULT_APPLICATION);
  now = g_date_time_new_now (gcal_context_get_timezone (context));
  start = g_date_time_add_weeks (now, -1);
  end = g_date_time_add_weeks (now, 3);

  range_changed |= g_set_date_time (&self->range_start, start);
  range_changed |= g_set_date_time (&self->range_end, end);

  /* The timeline listens to the link it holds, not to the provider. */
  if (range_changed && self->timeline_link)
    gcal_timeline_subscriber_range_changed (self->timeline_link);
}

/* e_sexp_encode_string() quotes and escapes the term and adds a leading space. */
static void
append_term_clause (GString     *query,
                    const gchar *term)
{
  g_string_append (query, "(or (contains? \"summary\"");
  e_sexp_encode_string (query, term);
  g_string_append (query, ") (contains? \"description\"");
  e_sexp_encode_string (query, term);
  g_string_append (query, "))");
}

static gboolean
execute_search (GcalShellSearchProvider *self)
{
  g_autoptr (GString) search_query = NULL;
  guint i;

  GCAL_ENTRY;

  maybe_update_range (self);

  search_query = g_string_new (NULL);
  append_term_clause (search_query, self->pending_search->terms[0]);

  for (i = 1; i < g_strv_length (self->pending_search->terms); i++)
    {
      g_string_prepend (search_query, "(and ");
      g_string_append_c (search_query, ' ');
      append_term_clause (search_query, self->pending_search->terms[i]);
      g_string_append_c (search_query, ')');
    }

  g_application_hold (g_application_get_default ());
  gcal_timeline_set_filter (self->timeline, search_query->str);

  if (self->pending_search && gcal_timeline_is_complete (self->timeline))
    on_timeline_completed_cb (self->timeline, NULL, self);

  GCAL_RETURN (FALSE);
}

static void
schedule_search (GcalShellSearchProvider *self,
                 GDBusMethodInvocation   *invocation,
                 gchar                  **terms)
{
  GCAL_ENTRY;

  /* don't attempt searches for nothing or for a single character */
  if (g_strv_length (terms) == 0 ||
      (g_strv_length (terms) == 1 && g_utf8_strlen (terms[0], -1) <= 1))
    {
      g_dbus_method_invocation_return_value (invocation, g_variant_new ("(as)", NULL));
      GCAL_RETURN ();
    }

  if (self->pending_search != NULL)
    {
      /* A newer search replaces it: answer the older call, empty, as the
       * other paths that finish a pending search do. */
      g_dbus_method_invocation_return_value (self->pending_search->invocation, g_variant_new ("(as)", NULL));
      g_clear_object (&self->pending_search->invocation);
      g_strfreev (self->pending_search->terms);

      g_application_release (g_application_get_default ());
    }
  else
    {
      self->pending_search = g_new0 (PendingSearch, 1);
    }

  self->pending_search->invocation = g_object_ref (invocation);
  self->pending_search->terms = g_strdupv (terms);

  execute_search (self);

  GCAL_EXIT;
}


/*
 * Callbacks
 */

static gboolean
get_initial_result_set_cb (GcalShellSearchProvider  *self,
                           GDBusMethodInvocation    *invocation,
                           gchar                   **terms,
                           GcalShellSearchProvider2 *skel)
{
  schedule_search (self, invocation, terms);
  return TRUE;
}

static gboolean
get_subsearch_result_set_cb (GcalShellSearchProvider  *self,
                             GDBusMethodInvocation    *invocation,
                             gchar                   **previous_results,
                             gchar                   **terms,
                             GcalShellSearchProvider2 *skel)
{
  schedule_search (self, invocation, terms);
  return TRUE;
}

static gboolean
get_result_metas_cb (GcalShellSearchProvider  *self,
                     GDBusMethodInvocation    *invocation,
                     gchar                   **results,
                     GcalShellSearchProvider2 *skel)
{
  g_autoptr (GHashTable) uid_to_event = NULL;
  GVariantBuilder abuilder, builder;
  GcalEvent *event;
  gchar *uuid;
  gint i;

  GCAL_ENTRY;

  uid_to_event = g_hash_table_new (g_str_hash, g_str_equal);

  for (size_t i = 0; self->events && i < g_list_model_get_n_items (self->events); i++)
    {
      g_autoptr (GcalEvent) event = g_list_model_get_item (self->events, i);

      /* The model holds its own reference, so the borrowed key stays valid. */
      if (!g_hash_table_insert (uid_to_event, (gpointer) gcal_event_get_uid (event), event))
        g_debug ("Shell search model lists the event %s twice", gcal_event_get_uid (event));
    }

  g_variant_builder_init (&abuilder, G_VARIANT_TYPE ("aa{sv}"));
  for (i = 0; i < g_strv_length (results); i++)
    {
      g_autoptr (GdkPaintable) paintable = NULL;
      g_autoptr (GdkTexture) texture = NULL;
      g_autoptr (GVariant) icon_variant = NULL;
      g_autoptr (GDateTime) local_datetime = NULL;
      g_autofree gchar *start_date = NULL;
      g_autofree gchar *desc = NULL;
      const gchar *location;

      uuid = results[i];
      event = g_hash_table_lookup (uid_to_event, uuid);

      /* The Shell may ask about a result whose event has since gone away:
       * describe only the results that still exist. */
      if (!event)
        {
          g_debug ("Shell search result %s is no longer available", uuid);
          continue;
        }

      g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
      g_variant_builder_add (&builder, "{sv}", "id", g_variant_new_string (uuid));
      g_variant_builder_add (&builder, "{sv}", "name", g_variant_new_string (gcal_event_get_summary (event)));

      paintable = gcal_util_get_circle_paintable_from_color (gcal_event_get_color (event), 96);
      texture = paintable_to_texture (paintable);
      if (texture)
        {
          icon_variant = g_icon_serialize (G_ICON (texture));
          if (icon_variant)
            g_variant_builder_add (&builder, "{sv}", "icon", icon_variant);
        }

      local_datetime = g_date_time_to_local (gcal_event_get_date_start (event));
      start_date = g_date_time_format (local_datetime, gcal_event_get_all_day (event) ? "%x" : "%c");

      location = gcal_event_get_location (event);
      if (location && *location)
        desc = g_strconcat (start_date, ". ", location, NULL);
      else
        desc = g_strdup (start_date);

      g_variant_builder_add (&builder, "{sv}", "description", g_variant_new_string (desc));
      g_variant_builder_add_value (&abuilder, g_variant_builder_end (&builder));
    }
  g_dbus_method_invocation_return_value (invocation, g_variant_new ("(aa{sv})", &abuilder));

  GCAL_RETURN (TRUE);
}

static gboolean
activate_result_cb (GcalShellSearchProvider  *self,
                    GDBusMethodInvocation    *invocation,
                    gchar                    *result,
                    gchar                   **terms,
                    guint32                   timestamp,
                    GcalShellSearchProvider2 *skel)
{
  g_autoptr (GcalEvent) event = NULL;
  GApplication *application;

  GCAL_ENTRY;

  for (size_t i = 0; self->events && i < g_list_model_get_n_items (self->events); i++)
    {
      g_autoptr (GcalEvent) candidate = g_list_model_get_item (self->events, i);

      if (g_strcmp0 (result, gcal_event_get_uid (candidate)) == 0)
        {
          event = g_steal_pointer (&candidate);
          break;
        }
    }

  application = g_application_get_default ();

  if (event)
    {
      gcal_application_set_uuid (GCAL_APPLICATION (application), result);
      gcal_application_set_initial_date (GCAL_APPLICATION (application), gcal_event_get_date_start (event));
    }
  else
    {
      /* The result outlived its event: open Calendar with nothing selected. */
      g_debug ("Shell search result %s is no longer available", result);
      gcal_application_set_uuid (GCAL_APPLICATION (application), NULL);
      gcal_application_set_initial_date (GCAL_APPLICATION (application), NULL);
    }

  g_application_activate (application);
  gcal_shell_search_provider2_complete_activate_result (skel, invocation);

  GCAL_RETURN (TRUE);
}

static gboolean
launch_search_cb (GcalShellSearchProvider  *self,
                  GDBusMethodInvocation    *invocation,
                  gchar                   **terms,
                  guint32                   timestamp,
                  GcalShellSearchProvider2 *skel)
{
  g_autofree gchar *terms_joined = NULL;
  GApplication *application;
  GcalWindow *window;

  GCAL_ENTRY;

  application = g_application_get_default ();
  g_application_activate (application);

  terms_joined = g_strjoinv (" ", terms);
  window = (GcalWindow *) gtk_application_get_active_window (GTK_APPLICATION (application));
  if (window)
    gcal_window_set_search_query (window, terms_joined);
  gcal_shell_search_provider2_complete_launch_search (skel, invocation);

  GCAL_RETURN (TRUE);
}

static void
on_timeline_completed_cb (GcalTimeline            *timeline,
                          GParamSpec              *pspec,
                          GcalShellSearchProvider *self)
{
  GVariantBuilder builder;
  g_autoptr (GtkSortListModel) sorted_events = NULL;
  time_t current_time_t;

  GCAL_ENTRY;

  if (!self->pending_search)
    GCAL_RETURN ();

  if (!gcal_timeline_is_complete (timeline))
    GCAL_RETURN ();

  if (!self->events || g_list_model_get_n_items (self->events) == 0)
    {
      g_dbus_method_invocation_return_value (self->pending_search->invocation, g_variant_new ("(as)", NULL));
      GCAL_GOTO (out);
    }

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("as"));

  current_time_t = time (NULL);
  sorted_events = gtk_sort_list_model_new (g_object_ref (self->events),
                                           GTK_SORTER (gtk_custom_sorter_new ((GCompareDataFunc) sort_event_data,
                                                                              &current_time_t,
                                                                              NULL)));

  for (size_t i = 0; i < g_list_model_get_n_items(G_LIST_MODEL (sorted_events)); i++)
    {
      g_autoptr (GcalEvent) event = g_list_model_get_item (G_LIST_MODEL (sorted_events), i);

      g_variant_builder_add (&builder, "s", gcal_event_get_uid (event));
    }

  g_clear_object (&sorted_events);

  g_dbus_method_invocation_return_value (self->pending_search->invocation, g_variant_new ("(as)", &builder));

out:
  g_clear_object (&self->pending_search->invocation);
  g_clear_pointer (&self->pending_search->terms, g_strfreev);
  g_clear_pointer (&self->pending_search, g_free);
  g_application_release (g_application_get_default ());

  GCAL_EXIT;
}

static void
on_manager_calendar_added_cb (GcalManager             *manager,
                              GcalCalendar            *calendar,
                              GcalShellSearchProvider *self)
{
  GCAL_ENTRY;

  if (self->timeline)
    gcal_timeline_add_calendar (self->timeline, calendar);

  GCAL_EXIT;
}

static void
on_manager_calendar_removed_cb (GcalManager             *manager,
                                GcalCalendar            *calendar,
                                GcalShellSearchProvider *self)
{
  GCAL_ENTRY;

  if (self->timeline)
    gcal_timeline_remove_calendar (self->timeline, calendar);

  GCAL_EXIT;
}

/*
 * GcalTimelineSubscriber iface
 */

static GcalRange*
gcal_shell_search_provider_get_range (GcalTimelineSubscriber *subscriber)
{
  GcalShellSearchProvider *self = GCAL_SHELL_SEARCH_PROVIDER (subscriber);

  return gcal_range_new (self->range_start, self->range_end, GCAL_RANGE_DEFAULT);
}

static void
gcal_shell_search_provider_set_model (GcalTimelineSubscriber *subscriber,
                                      GListModel             *model)
{
  GcalShellSearchProvider *self = GCAL_SHELL_SEARCH_PROVIDER (subscriber);

  GCAL_ENTRY;

  g_set_object (&self->events, model);

  GCAL_EXIT;
}

static void
gcal_timeline_subscriber_interface_init (GcalTimelineSubscriberInterface *iface)
{
  iface->get_range = gcal_shell_search_provider_get_range;
  iface->set_model = gcal_shell_search_provider_set_model;
}


/*
 * GObject overrides
 */

static void
gcal_shell_search_provider_dispose (GObject *object)
{
  GcalShellSearchProvider *self = (GcalShellSearchProvider *) object;

  /* A search still waiting for its timeline gets an empty answer, and the
   * application hold it took is released. */
  if (self->pending_search)
    {
      g_dbus_method_invocation_return_value (self->pending_search->invocation, g_variant_new ("(as)", NULL));
      g_clear_object (&self->pending_search->invocation);
      g_clear_pointer (&self->pending_search->terms, g_strfreev);
      g_clear_pointer (&self->pending_search, g_free);
      g_application_release (g_application_get_default ());
    }

  if (self->timeline)
    {
      g_signal_handlers_disconnect_by_data (self->timeline, self);
      gcal_timeline_remove_subscriber (self->timeline, self->timeline_link);
      g_clear_object (&self->timeline);
    }

  if (self->timeline_link)
    {
      GCAL_SHELL_SEARCH_TIMELINE_LINK (self->timeline_link)->provider = NULL;
      g_clear_object (&self->timeline_link);
    }

  g_clear_object (&self->events);

  G_OBJECT_CLASS (gcal_shell_search_provider_parent_class)->dispose (object);
}

static void
gcal_shell_search_provider_finalize (GObject *object)
{
  GcalShellSearchProvider *self = (GcalShellSearchProvider *) object;

  gcal_clear_date_time (&self->range_start);
  gcal_clear_date_time (&self->range_end);
  g_clear_object (&self->skel);

  G_OBJECT_CLASS (gcal_shell_search_provider_parent_class)->finalize (object);
}

static void
gcal_shell_search_provider_constructed (GObject *object)
{
  GcalShellSearchProvider *self = (GcalShellSearchProvider *) object;

  GcalContext *context = gcal_application_get_context (GCAL_DEFAULT_APPLICATION);
  GcalManager *manager = gcal_context_get_manager (context);

  GcalShellSearchTimelineLink *link;

  self->timeline = g_object_new (GCAL_TYPE_TIMELINE,
                                 "expand-recurrences", FALSE,
                                 NULL);
  g_signal_connect (self->timeline, "notify::complete", G_CALLBACK (on_timeline_completed_cb), self);

  /* Without a subscriber the timeline never starts its calendar views, never
   * becomes complete, and the provider never receives an event model. Set the
   * search range first: the subscriber's get_range() needs valid dates. */
  maybe_update_range (self);
  link = g_object_new (GCAL_TYPE_SHELL_SEARCH_TIMELINE_LINK, NULL);
  link->provider = self;
  self->timeline_link = GCAL_TIMELINE_SUBSCRIBER (link);
  gcal_timeline_add_subscriber (self->timeline, self->timeline_link);

  /* The manager outlives the provider: disconnect when it goes. */
  g_signal_connect_object (manager, "calendar-added", G_CALLBACK (on_manager_calendar_added_cb), self, 0);
  g_signal_connect_object (manager, "calendar-removed", G_CALLBACK (on_manager_calendar_removed_cb), self, 0);
}

static void
gcal_shell_search_provider_class_init (GcalShellSearchProviderClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = gcal_shell_search_provider_dispose;
  object_class->finalize = gcal_shell_search_provider_finalize;
  object_class->constructed = gcal_shell_search_provider_constructed;
}

static void
gcal_shell_search_provider_init (GcalShellSearchProvider *self)
{
  self->skel = gcal_shell_search_provider2_skeleton_new ();

  g_signal_connect_object (self->skel, "handle-get-initial-result-set", G_CALLBACK (get_initial_result_set_cb), self, G_CONNECT_SWAPPED);
  g_signal_connect_object (self->skel, "handle-get-subsearch-result-set", G_CALLBACK (get_subsearch_result_set_cb), self, G_CONNECT_SWAPPED);
  g_signal_connect_object (self->skel, "handle-get-result-metas", G_CALLBACK (get_result_metas_cb), self, G_CONNECT_SWAPPED);
  g_signal_connect_object (self->skel, "handle-activate-result", G_CALLBACK (activate_result_cb), self, G_CONNECT_SWAPPED);
  g_signal_connect_object (self->skel, "handle-launch-search", G_CALLBACK (launch_search_cb), self, G_CONNECT_SWAPPED);
}

GcalShellSearchProvider*
gcal_shell_search_provider_new (void)
{
  return g_object_new (GCAL_TYPE_SHELL_SEARCH_PROVIDER,
                       NULL);
}

gboolean
gcal_shell_search_provider_dbus_export (GcalShellSearchProvider  *self,
                                        GDBusConnection          *connection,
                                        const gchar              *object_path,
                                        GError                  **error)
{
  return g_dbus_interface_skeleton_export (G_DBUS_INTERFACE_SKELETON (self->skel), connection, object_path, error);
}

void
gcal_shell_search_provider_dbus_unexport (GcalShellSearchProvider *self,
                                          GDBusConnection         *connection,
                                          const gchar             *object_path)
{
  if (g_dbus_interface_skeleton_has_connection (G_DBUS_INTERFACE_SKELETON (self->skel), connection))
    g_dbus_interface_skeleton_unexport_from_connection (G_DBUS_INTERFACE_SKELETON (self->skel), connection);
}
