/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "config.h"
#include "gcal-conference-event.h"

#include <libical/ical.h>

#define SECTION_BEGIN "[Calendar video conference]"
#define SECTION_END "[/Calendar video conference]"

static gboolean
host_matches (const char *host, const char *domain)
{
  return g_str_equal (host, domain) ||
         (g_str_has_suffix (host, domain) && strlen (host) > strlen (domain) &&
          host[strlen (host) - strlen (domain) - 1] == '.');
}

gboolean
gcal_conference_event_validate_join_uri (const char *provider, const char *text)
{
  g_autoptr (GUri) uri = NULL;
  g_autofree char *host = NULL;
  const char *path;

  if (!text || !provider || strpbrk (text, "\r\n\t "))
    return FALSE;
  uri = g_uri_parse (text, G_URI_FLAGS_ENCODED, NULL);
  if (!uri || g_strcmp0 (g_uri_get_scheme (uri), "https") != 0 ||
      !g_uri_get_host (uri) || g_uri_get_userinfo (uri) ||
      (g_uri_get_port (uri) != -1 && g_uri_get_port (uri) != 443))
    return FALSE;
  host = g_ascii_strdown (g_uri_get_host (uri), -1);
  path = g_uri_get_path (uri);
  if (!path || !*path)
    return FALSE;
  if (g_str_equal (provider, "zoom"))
    {
      const char *query = g_uri_get_query (uri);
      g_autoptr (GHashTable) parameters = query
        ? g_uri_parse_params (query, -1, "&", G_URI_PARAMS_CASE_INSENSITIVE, NULL) : NULL;

      if (g_uri_get_fragment (uri) != NULL)
        return FALSE;
      if (query && (!parameters ||
                    g_hash_table_contains (parameters, "zak") ||
                    g_hash_table_contains (parameters, "host_key") ||
                    g_hash_table_contains (parameters, "hostkey") ||
                    g_hash_table_contains (parameters, "start_url") ||
                    g_hash_table_contains (parameters, "starturl")))
        return FALSE;
      return (host_matches (host, "zoom.us") || host_matches (host, "zoom.com")) &&
             g_str_has_prefix (path, "/j/");
    }
  if (g_str_equal (provider, "meet"))
    return g_str_equal (host, "meet.google.com");
  if (g_str_equal (provider, "teams"))
    return g_str_equal (host, "teams.microsoft.com") ||
           g_str_equal (host, "teams.cloud.microsoft") || g_str_equal (host, "teams.live.com");
  return FALSE;
}

static const char *
provider_name (const char *provider)
{
  if (g_str_equal (provider, "zoom"))
    return "Zoom";
  if (g_str_equal (provider, "meet"))
    return "Google Meet";
  return "Microsoft Teams";
}

static const char *
join_heading (const char *provider)
{
  if (g_str_equal (provider, "zoom")) return "Join Zoom meeting";
  if (g_str_equal (provider, "meet")) return "Join Google Meet";
  return "Join Microsoft Teams meeting";
}

static char *
describe_resource (const GcalConferenceResource *resource)
{
  /* Public, human-readable invitation text. Ownership remains exclusively in
   * the local journal; never serialize host identity, management IDs or tokens. */
  return g_strdup_printf ("%s\n%s", join_heading (resource->provider_id), resource->join_uri);
}

typedef struct
{
  char *uri;
  const char *provider;
  guint start, length;
  gboolean legacy;
} ManagedBlock;
static void
managed_block_clear (ManagedBlock *block)
{
  g_clear_pointer (&block->uri, g_free);
}
G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC (ManagedBlock, managed_block_clear)

static guint
count_token (const char *text, const char *token)
{
  guint count = 0;
  for (const char *p = text; p && (p = strstr (p, token)); p += strlen (token)) count++;
  return count;
}

/* 1: one exact supported block; 0: ordinary notes; -1: altered or ambiguous.
 * Known headings must occupy their own line. Matching public text is only a
 * presentation aid: callers still need the journal's exact owned resource. */
static int
read_managed_block (const char *description, ManagedBlock *block)
{
  const char *providers[] = { "zoom", "meet", "teams" };
  guint old_count = 0, clean_count = 0, headings = 0;
  gboolean invalid = FALSE;
  if (!description) return 0;
  for (const char *line = description; line; )
    {
      for (guint i = 0; i < G_N_ELEMENTS (providers); i++)
        {
          const char *heading = join_heading (providers[i]);
          gsize len = strlen (heading);
          if (g_str_has_prefix (line, heading) &&
              (line[len] == '\0' || line[len] == '\n' || line[len] == '\r'))
            headings++;
        }
      const char *newline = strchr (line, '\n');
      line = newline ? newline + 1 : NULL;
    }
  guint begins = count_token (description, SECTION_BEGIN), ends = count_token (description, SECTION_END);
  if (!headings && !begins && !ends) return 0; /* Ordinary notes need no regex. */
  for (guint i = 0; i < G_N_ELEMENTS (providers); i++)
    {
      for (guint legacy = 0; legacy <= 1; legacy++)
        {
          g_autofree char *heading = g_regex_escape_string (legacy ? provider_name (providers[i]) : join_heading (providers[i]), -1);
          g_autofree char *pattern = legacy
            ? g_strdup_printf ("^\\[Calendar video conference\\]\\r?\\n%s\\r?\\n(https://[^\\s]+)\\r?\\n\\[/Calendar video conference\\](?=\\r?\\n|\\z)", heading)
            : g_strdup_printf ("^%s\\r?\\n(https://[^\\s]+)(?=\\r?\\n|\\z)", heading);
          g_autoptr (GRegex) regex = g_regex_new (pattern, G_REGEX_MULTILINE, 0, NULL);
          g_autoptr (GMatchInfo) match = NULL;
          g_regex_match (regex, description, 0, &match);
          while (g_match_info_matches (match))
            {
              g_autofree char *uri = g_match_info_fetch (match, 1);
              if (!gcal_conference_event_validate_join_uri (providers[i], uri)) invalid = TRUE;
              else
                {
                  int start, end;
                  g_match_info_fetch_pos (match, 0, &start, &end);
                  g_free (block->uri);
                  block->uri = g_steal_pointer (&uri);
                  block->provider = providers[i];
                  block->start = start;
                  block->length = end - start;
                  block->legacy = legacy;
                  if (legacy) old_count++; else clean_count++;
                }
              g_match_info_next (match, NULL);
            }
        }
    }
  if (invalid || old_count + clean_count > 1 || headings != clean_count ||
      begins != old_count || ends != old_count)
    return -1;
  return old_count + clean_count ? 1 : 0;
}

gboolean
gcal_conference_description_extract (const char *description, char **out_description, char **out_uri)
{
  g_auto (ManagedBlock) block = { 0 };
  if (read_managed_block (description, &block) != 1) return FALSE;
  if (out_description)
    *out_description = g_strdup_printf ("%.*s%s", block.start, description, description + block.start + block.length);
  if (out_uri) *out_uri = g_steal_pointer (&block.uri);
  return TRUE;
}

static gboolean
conflict (GError **error)
{
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT,
                       "Conference details have changed; review them before replacing or removing them");
  return FALSE;
}

#ifdef HAVE_ICAL_CONFERENCE
static icalcomponent *
native_component (GcalEvent *event)
{
  ICalComponent *ical = e_cal_component_get_icalcomponent (gcal_event_get_component (event));

  return i_cal_object_get_native (I_CAL_OBJECT (ical));
}

static gboolean
has_other_conference (GcalEvent *event, const char *uri)
{
  icalcomponent *component = native_component (event);

  for (icalproperty *p = icalcomponent_get_first_property (component, ICAL_CONFERENCE_PROPERTY);
       p; p = icalcomponent_get_next_property (component, ICAL_CONFERENCE_PROPERTY))
    if (g_strcmp0 (icalproperty_get_conference (p), uri) != 0)
      return TRUE;
  return FALSE;
}
#endif

gboolean
gcal_conference_event_apply (GcalEvent                    *event,
                             const GcalConferenceResource *resource,
                             GError                      **error)
{
  const char *description = gcal_event_get_description (event);
  g_auto (ManagedBlock) managed = { 0 };
  g_autofree char *block = NULL;
  g_autofree char *updated = NULL;
  if (!gcal_conference_event_validate_join_uri (resource->provider_id, resource->join_uri))
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE,
                           "The provider did not return a valid public conference link");
      return FALSE;
    }
  int status = read_managed_block (description, &managed);
  if (status < 0 || (status == 1 && (g_strcmp0 (managed.provider, resource->provider_id) || g_strcmp0 (managed.uri, resource->join_uri))))
    return conflict (error);
#ifdef HAVE_ICAL_CONFERENCE
  if (has_other_conference (event, resource->join_uri)) return conflict (error);
#endif
  block = describe_resource (resource);
  if (status == 0)
    updated = description && *description ? g_strconcat (description, "\n\n", block, NULL) : g_strdup (block);
  else if (managed.legacy)
    /* Migrate only the exact old owned block; preserve all surrounding notes. */
    updated = g_strdup_printf ("%.*s%s%s", managed.start, description, block, description + managed.start + managed.length);
  if (updated) gcal_event_set_description (event, updated);
#ifdef HAVE_ICAL_CONFERENCE
  {
    icalcomponent *component = native_component (event);

    if (!icalcomponent_get_first_property (component, ICAL_CONFERENCE_PROPERTY))
      icalcomponent_add_property (component, icalproperty_new_conference (resource->join_uri));
  }
#endif
  return TRUE;
}

gboolean
gcal_conference_event_remove (GcalEvent                    *event,
                              const GcalConferenceResource *resource,
                              GError                      **error)
{
  const char *description = gcal_event_get_description (event);
  g_auto (ManagedBlock) block = { 0 };
  g_autofree char *before = NULL;
  g_autofree char *updated = NULL;
  if (!gcal_conference_event_validate_join_uri (resource->provider_id, resource->join_uri) ||
      read_managed_block (description, &block) != 1 ||
      g_strcmp0 (block.provider, resource->provider_id) || g_strcmp0 (block.uri, resource->join_uri))
    return conflict (error);
  gsize offset = block.start;
  const char *after = description + block.start + block.length;
  if (offset >= 4 && !strncmp (description + offset - 4, "\r\n\r\n", 4)) offset -= 4;
  else if (offset >= 2 && description[offset - 1] == '\n' && description[offset - 2] == '\n') offset -= 2;
  else if (offset == 0 && g_str_has_prefix (after, "\r\n\r\n")) after += 4;
  else if (offset == 0 && g_str_has_prefix (after, "\n\n")) after += 2;
  before = g_strndup (description, offset);
  updated = g_strconcat (before, after, NULL);
  gcal_event_set_description (event, *updated ? updated : NULL);
#ifdef HAVE_ICAL_CONFERENCE
  {
    icalcomponent *component = native_component (event);
    icalproperty *p = icalcomponent_get_first_property (component, ICAL_CONFERENCE_PROPERTY);

    while (p)
      {
        icalproperty *next = icalcomponent_get_next_property (component, ICAL_CONFERENCE_PROPERTY);

        if (g_strcmp0 (icalproperty_get_conference (p), resource->join_uri) == 0)
          {
            icalcomponent_remove_property (component, p);
            icalproperty_free (p);
          }
        p = next;
      }
  }
#endif
  return TRUE;
}

gboolean
gcal_conference_event_migrate_legacy (GcalEvent                    *event,
                                      const GcalConferenceResource *resource,
                                      GError                      **error)
{
  g_auto (ManagedBlock) managed = { 0 };
  int status = read_managed_block (gcal_event_get_description (event), &managed);
  if (status < 0 || (status == 1 && (g_strcmp0 (managed.provider, resource->provider_id) || g_strcmp0 (managed.uri, resource->join_uri))))
    return conflict (error);
#ifdef HAVE_ICAL_CONFERENCE
  if (has_other_conference (event, resource->join_uri)) return conflict (error);
#endif
  if (status == 0 || !managed.legacy) return TRUE;
  return gcal_conference_event_apply (event, resource, error);
}

static char *
find_public_uri (const char *text)
{
  g_autoptr (GRegex) regex = NULL;
  g_autoptr (GMatchInfo) match = NULL;
  const char *providers[] = { "zoom", "meet", "teams" };

  if (!text)
    return NULL;
  regex = g_regex_new ("https://[^\\s<>]+", 0, 0, NULL);
  g_regex_match (regex, text, 0, &match);
  while (g_match_info_matches (match))
    {
      g_autofree char *candidate = g_match_info_fetch (match, 0);

      for (guint i = 0; i < G_N_ELEMENTS (providers); i++)
        if (gcal_conference_event_validate_join_uri (providers[i], candidate))
          return g_steal_pointer (&candidate);
      g_match_info_next (match, NULL);
    }
  return NULL;
}

static char *
find_generated_uri (const char *description)
{
  g_auto (ManagedBlock) block = { 0 };
  if (read_managed_block (description, &block) == 1) return g_steal_pointer (&block.uri);
  return NULL;
}
char *
gcal_conference_component_dup_join_uri (ECalComponent *component)
{
  char *uri;
  /* Google Calendar's CalDAV/iCalendar export carries its first-party Meet
   * link independently of notes. This is public join data, never ownership. */
  ICalComponent *ical = e_cal_component_get_icalcomponent (component);
  g_autofree char *google = e_cal_util_component_dup_x_property (ical, "X-GOOGLE-CONFERENCE");
#ifdef HAVE_ICAL_CONFERENCE
  icalcomponent *native = i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (component)));
  for (icalproperty *p = icalcomponent_get_first_property (native, ICAL_CONFERENCE_PROPERTY); p; p = icalcomponent_get_next_property (native, ICAL_CONFERENCE_PROPERTY))
    {
      uri = find_public_uri (icalproperty_get_conference (p));
      if (uri)
        return uri;
    }
#endif
  GSList *descriptions = e_cal_component_get_descriptions (component);
  uri = NULL;
  /* Servers may discard CONFERENCE. The canonical generated block remains the
   * current link even when a replaced link is preserved in ordinary notes. */
  for (GSList *item = descriptions; item && !uri; item = item->next)
    uri = find_generated_uri (e_cal_component_text_get_value (item->data));
  if (!uri && google && gcal_conference_event_validate_join_uri ("meet", google))
    uri = g_strdup (google);
  for (GSList *item = descriptions; item && !uri; item = item->next)
    uri = find_public_uri (e_cal_component_text_get_value (item->data));
  g_slist_free_full (descriptions, e_cal_component_text_free);
  if (uri)
    return uri;
  g_autofree char *location = e_cal_component_get_location (component);
  return find_public_uri (location);
}
char *
gcal_conference_event_dup_join_uri (GcalEvent *event)
{
  return gcal_conference_component_dup_join_uri (gcal_event_get_component (event));
}

gboolean
gcal_conference_event_prepare_replacement (GcalEvent *event, const char *uri, GError **error)
{
  const char *description = gcal_event_get_description (event);
  const char *providers[] = { "zoom", "meet", "teams" };
  const char *provider = NULL;
  for (guint i = 0; i < G_N_ELEMENTS (providers); i++)
    if (gcal_conference_event_validate_join_uri (providers[i], uri)) provider = providers[i];
  if (uri && !provider) return conflict (error);
#ifdef HAVE_ICAL_CONFERENCE
  if (has_other_conference (event, uri)) return conflict (error);
#endif
  g_auto (ManagedBlock) managed = { 0 };
  int status = read_managed_block (description, &managed);
  if (status < 0) return conflict (error);
  if (status == 1)
    {
      /* Explicit link replacement is not ownership adoption. Never remove a
       * partial, foreign, or duplicate block or any ordinary link in notes. */
      GcalConferenceResource resource = { .provider_id = (char *) provider, .join_uri = (char *) uri };
      if (!provider || !gcal_conference_event_remove (event, &resource, error)) return FALSE;
    }
#ifdef HAVE_ICAL_CONFERENCE
  {
    icalcomponent *component = native_component (event);
    icalproperty *property;
    while ((property = icalcomponent_get_first_property (component, ICAL_CONFERENCE_PROPERTY)))
      {
        icalcomponent_remove_property (component, property);
        icalproperty_free (property);
      }
  }
#endif
  if (uri)
    {
      icalcomponent *component = i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (gcal_event_get_component (event))));
      icalproperty *p = icalcomponent_get_first_property (component, ICAL_X_PROPERTY);
      while (p)
        {
          icalproperty *next = icalcomponent_get_next_property (component, ICAL_X_PROPERTY);
          const char *name = icalproperty_get_x_name (p);
          const char *val = icalproperty_get_x (p);
          if (!val)
            val = icalproperty_get_value_as_string (p);
          if (name && g_ascii_strcasecmp (name, "X-GOOGLE-CONFERENCE") == 0 &&
              g_strcmp0 (val, uri) == 0)
            {
              icalcomponent_remove_property (component, p);
              icalproperty_free (p);
            }
          p = next;
        }
    }
  return TRUE;
}
