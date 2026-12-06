/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "gcal-conference-accounts.h"

char *
gcal_conference_accounts_resolve_sources (GListModel  *sources,
                                          ESource     *source,
                                          GError     **error)
{
  g_autoptr (GHashTable) by_uid = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
  g_autoptr (GHashTable) visited = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autofree char *goa_id = NULL;
  g_autofree char *collection_uid = NULL;
  ESource *current = source;

  g_return_val_if_fail (G_IS_LIST_MODEL (sources), NULL);
  g_return_val_if_fail (E_IS_SOURCE (source), NULL);

  for (guint i = 0; i < g_list_model_get_n_items (sources); i++)
    {
      ESource *item = g_list_model_get_item (sources, i);
      const char *uid = e_source_get_uid (item);

      if (!uid || !*uid || g_hash_table_contains (by_uid, uid))
        {
          g_object_unref (item);
          goto invalid;
        }
      g_hash_table_insert (by_uid, g_strdup (uid), item);
    }

  while (current)
    {
      const char *uid = e_source_get_uid (current);
      const char *parent;

      if (!uid || !*uid || g_hash_table_contains (visited, uid))
        goto invalid;
      g_hash_table_add (visited, g_strdup (uid));

      if (e_source_has_extension (current, E_SOURCE_EXTENSION_GOA))
        {
          ESourceGoa *goa = e_source_get_extension (current, E_SOURCE_EXTENSION_GOA);
          const char *id = e_source_goa_get_account_id (goa);

          if (!id || !*id || (goa_id && !g_str_equal (goa_id, id)))
            goto invalid;
          if (!goa_id)
            goa_id = g_strdup (id);
        }
      /* The outermost collection owns nested calendars and collections. */
      if (e_source_has_extension (current, E_SOURCE_EXTENSION_COLLECTION))
        {
          g_free (collection_uid);
          collection_uid = g_strdup (uid);
        }

      parent = e_source_get_parent (current);
      if (!parent || !*parent)
        break;
      current = g_hash_table_lookup (by_uid, parent);
      if (!current)
        goto invalid;
    }

  if (goa_id)
    return g_strconcat ("goa:", goa_id, NULL);
  if (collection_uid)
    return g_strconcat ("collection:", collection_uid, NULL);
  return g_strconcat ("source:", e_source_get_uid (source), NULL);

invalid:
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE,
                       "Calendar account ancestry is missing or ambiguous");
  return NULL;
}

char *
gcal_conference_accounts_resolve (ESourceRegistry  *registry,
                                  ESource          *source,
                                  GError          **error)
{
  g_autoptr (GListStore) model = g_list_store_new (E_TYPE_SOURCE);
  GList *sources;

  g_return_val_if_fail (E_IS_SOURCE_REGISTRY (registry), NULL);
  sources = e_source_registry_list_sources (registry, NULL);
  for (GList *l = sources; l; l = l->next)
    g_list_store_append (model, l->data);
  g_list_free_full (sources, g_object_unref);
  return gcal_conference_accounts_resolve_sources (G_LIST_MODEL (model), source, error);
}
