/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-event-removal.h"
#include "gcal-application-lifetime.h"
struct _GcalEventRemoval
{
  GObject parent_instance;
  GcalManager *manager;
  GcalConferenceManager *conference_manager;
  GcalEvent *event;
  GApplication *application;
  GcalRecurrenceModType mod;
  gboolean undone, started, cleanup_pending;
};
G_DEFINE_FINAL_TYPE (GcalEventRemoval, gcal_event_removal, G_TYPE_OBJECT)
static void
release_application (GcalEventRemoval *self)
{
  if (!self->application) return;
  gcal_application_operation_release (self->application);
  g_clear_object (&self->application);
}

static void
hold_application (GcalEventRemoval *self)
{
  GApplication *application = g_application_get_default ();
  if (self->application || !application) return;
  self->application = g_object_ref (application);
  gcal_application_operation_hold (application);
}

static void
finalize (GObject *object)
{
  GcalEventRemoval *self = GCAL_EVENT_REMOVAL (object);
  g_clear_object (&self->manager);
  g_clear_object (&self->conference_manager);
  g_clear_object (&self->event);
  release_application (self);
  G_OBJECT_CLASS (gcal_event_removal_parent_class)->finalize (object);
}
static void
gcal_event_removal_class_init (GcalEventRemovalClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = finalize;
  g_signal_new ("finished", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_BOOLEAN, G_TYPE_ERROR);
}
static void
gcal_event_removal_init (GcalEventRemoval *self)
{
}
GcalEventRemoval *
gcal_event_removal_new (GcalManager *manager, GcalConferenceManager *conference_manager, GcalEvent *event, GcalRecurrenceModType mod)
{
  GcalEventRemoval *self = g_object_new (GCAL_TYPE_EVENT_REMOVAL, NULL);
  self->manager = g_object_ref (manager);
  self->conference_manager = conference_manager ? g_object_ref (conference_manager) : NULL;
  self->event = gcal_event_new_from_event (event);
  self->mod = mod;
  /* A pending Undo decision is part of the deletion lifecycle too. */
  hold_application (self);
  return self;
}
gboolean
gcal_event_removal_undo (GcalEventRemoval *self)
{
  if (self->started)
    return FALSE;
  self->undone = TRUE;
  release_application (self);
  return TRUE;
}
static void
on_removed (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GcalEventRemoval) self = data;
  g_autoptr (GError) error = NULL;
  gboolean success;
  if (self->conference_manager)
    {
      g_autoptr (GcalConferenceOperation) operation = gcal_conference_manager_remove_operation_finish (self->conference_manager, result, &error);
      success = operation != NULL;
      self->cleanup_pending = operation && operation->state != GCAL_CONFERENCE_OPERATION_DONE;
    }
  else
    {
      g_autoptr (GcalCalendarWriteResult) receipt = gcal_manager_remove_event_finish (self->manager, result, &error);
      success = receipt && receipt->outcome == GCAL_CALENDAR_WRITE_CONFIRMED;
      if (!success && !error)
        g_set_error_literal (&error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "Event deletion has not been confirmed");
    }
  g_signal_emit_by_name (self, "finished", success, error);
  release_application (self);
}
gboolean
gcal_event_removal_commit (GcalEventRemoval *self)
{
  if (self->undone || self->started)
    return FALSE;
  self->started = TRUE;
  hold_application (self);
  if (self->conference_manager)
    gcal_conference_manager_remove_async (self->conference_manager, self->event, self->mod, NULL, on_removed, g_object_ref (self));
  else
    gcal_manager_remove_event_async (self->manager, self->event, self->mod, NULL, on_removed, g_object_ref (self));
  return TRUE;
}
GcalEvent *
gcal_event_removal_get_event (GcalEventRemoval *self)
{
  return self->event;
}
GcalRecurrenceModType
gcal_event_removal_get_mod (GcalEventRemoval *self)
{
  return self->mod;
}

gboolean
gcal_event_removal_get_cleanup_pending (GcalEventRemoval *self)
{
  return self->cleanup_pending;
}

/* Compatibility entry point; every asynchronous application write now shares
 * the same lifetime tracker. */
void
gcal_event_removal_quit_application (GApplication *application)
{
  gcal_application_quit_when_idle (application);
}
