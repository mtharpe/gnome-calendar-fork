/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-types.h"

G_BEGIN_DECLS

typedef struct
{
  char *operation_uuid;
  char *title;
  GDateTime *start;
  GDateTime *end;
  char *timezone;
  gboolean recurring;
} GcalConferenceRequest;
GcalConferenceRequest *gcal_conference_request_new (const char *, const char *, GDateTime *, GDateTime *, const char *, gboolean);
GcalConferenceRequest *gcal_conference_request_copy (const GcalConferenceRequest *);
void gcal_conference_request_free (GcalConferenceRequest *);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GcalConferenceRequest, gcal_conference_request_free)

#define GCAL_TYPE_CONFERENCE_PROVIDER (gcal_conference_provider_get_type ())
G_DECLARE_INTERFACE (GcalConferenceProvider, gcal_conference_provider, GCAL, CONFERENCE_PROVIDER, GObject)
struct _GcalConferenceProviderInterface
{
  GTypeInterface parent_iface;
  const char *(*get_id) (GcalConferenceProvider *);
  GcalConferenceCapabilities (*get_capabilities) (GcalConferenceProvider *);
  /* Mutating calls MUST use UNKNOWN_OUTCOME for any possibly applied request;
   * AUTH_REQUIRED/INELIGIBLE/UNSUPPORTED/REMOTE_FAILURE mean confirmed rejection.
   * All vfunc inputs are borrowed immutable snapshots; retain/copy for pending
   * work. Return GTasks tagged with the matching public async entry point. */
  void (*create_async) (GcalConferenceProvider *, GcalConferenceConnection *, const GcalConferenceRequest *, GCancellable *, GAsyncReadyCallback, gpointer);
  void (*inspect_async) (GcalConferenceProvider *, GcalConferenceConnection *, const GcalConferenceResource *, GCancellable *, GAsyncReadyCallback, gpointer);
  void (*update_async) (GcalConferenceProvider *, GcalConferenceConnection *, const GcalConferenceRequest *, const GcalConferenceResource *, GCancellable *, GAsyncReadyCallback, gpointer);
  void (*delete_async) (GcalConferenceProvider *, GcalConferenceConnection *, const GcalConferenceResource *, GCancellable *, GAsyncReadyCallback, gpointer);
  void (*reconcile_async) (GcalConferenceProvider *, GcalConferenceConnection *, const GcalConferenceRequest *, GCancellable *, GAsyncReadyCallback, gpointer);
  /* Optional paired local website lifecycle. Connect returns an identity from
   * an authenticated provider response, using exactly the supplied UUID. It
   * must clean up an abandoned new profile on failure/cancellation. Disconnect
   * clears all browser data under the same lease as remote mutations. Neither
   * method writes account assignments or meeting ownership. */
  void (*connect_async) (GcalConferenceProvider *, const char *uuid, GcalConferenceConnection *nullable_existing, GCancellable *, GAsyncReadyCallback, gpointer);
  void (*disconnect_async) (GcalConferenceProvider *, GcalConferenceConnection *, GCancellable *, GAsyncReadyCallback, gpointer);
};
gboolean gcal_conference_provider_has_local_auth (GcalConferenceProvider *);
void gcal_conference_provider_connect_async (GcalConferenceProvider *, const char *, GcalConferenceConnection *, GCancellable *, GAsyncReadyCallback, gpointer);
GcalConferenceConnection *gcal_conference_provider_connect_finish (GcalConferenceProvider *, GAsyncResult *, GError **);
void gcal_conference_provider_disconnect_async (GcalConferenceProvider *, GcalConferenceConnection *, GCancellable *, GAsyncReadyCallback, gpointer);
gboolean gcal_conference_provider_disconnect_finish (GcalConferenceProvider *, GAsyncResult *, GError **);
const char *gcal_conference_provider_get_id (GcalConferenceProvider *);
GcalConferenceCapabilities gcal_conference_provider_get_capabilities (GcalConferenceProvider *);
gboolean gcal_conference_provider_owns_resource (GcalConferenceProvider *, GcalConferenceConnection *, const GcalConferenceResource *);
void gcal_conference_provider_create_async (GcalConferenceProvider *, GcalConferenceConnection *, const GcalConferenceRequest *, GCancellable *, GAsyncReadyCallback, gpointer);
GcalConferenceResource *gcal_conference_provider_create_finish (GcalConferenceProvider *, GAsyncResult *, GError **);
void gcal_conference_provider_inspect_async (GcalConferenceProvider *, GcalConferenceConnection *, const GcalConferenceResource *, GCancellable *, GAsyncReadyCallback, gpointer);
GcalConferenceResource *gcal_conference_provider_inspect_finish (GcalConferenceProvider *, GAsyncResult *, GError **);
void gcal_conference_provider_update_async (GcalConferenceProvider *, GcalConferenceConnection *, const GcalConferenceRequest *, const GcalConferenceResource *, GCancellable *, GAsyncReadyCallback, gpointer);
GcalConferenceResource *gcal_conference_provider_update_finish (GcalConferenceProvider *, GAsyncResult *, GError **);
void gcal_conference_provider_delete_async (GcalConferenceProvider *, GcalConferenceConnection *, const GcalConferenceResource *, GCancellable *, GAsyncReadyCallback, gpointer);
gboolean gcal_conference_provider_delete_finish (GcalConferenceProvider *, GAsyncResult *, GError **);
void gcal_conference_provider_reconcile_async (GcalConferenceProvider *, GcalConferenceConnection *, const GcalConferenceRequest *, GCancellable *, GAsyncReadyCallback, gpointer);
GcalConferenceResource *gcal_conference_provider_reconcile_finish (GcalConferenceProvider *, GAsyncResult *, GError **);
G_END_DECLS
