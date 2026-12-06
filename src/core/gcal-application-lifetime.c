/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-application-lifetime.h"

typedef struct
{
  guint pending;
  gboolean quit_requested;
} OperationLifetime;

static OperationLifetime *
get_lifetime (GApplication *application)
{
  OperationLifetime *lifetime = g_object_get_data (G_OBJECT (application), "gcal-operation-lifetime");
  if (!lifetime)
    {
      lifetime = g_new0 (OperationLifetime, 1);
      g_object_set_data_full (G_OBJECT (application), "gcal-operation-lifetime", lifetime, g_free);
    }
  return lifetime;
}

void
gcal_application_operation_hold (GApplication *application)
{
  g_return_if_fail (G_IS_APPLICATION (application));
  OperationLifetime *lifetime = get_lifetime (application);
  lifetime->pending++;
  g_application_hold (application);
  g_object_ref (application);
}

void
gcal_application_operation_release (GApplication *application)
{
  g_return_if_fail (G_IS_APPLICATION (application));
  OperationLifetime *lifetime = get_lifetime (application);
  g_return_if_fail (lifetime->pending > 0);
  lifetime->pending--;
  g_application_release (application);
  if (!lifetime->pending && lifetime->quit_requested)
    {
      lifetime->quit_requested = FALSE;
      g_application_quit (application);
    }
  g_object_unref (application);
}

void
gcal_application_quit_when_idle (GApplication *application)
{
  g_return_if_fail (G_IS_APPLICATION (application));
  OperationLifetime *lifetime = get_lifetime (application);
  /* Explicit quit bypasses GApplication holds, including reminder holds. Only
   * request it after every registered write has reached a recoverable outcome. */
  if (lifetime->pending)
    lifetime->quit_requested = TRUE;
  else
    g_application_quit (application);
}
