/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <string.h>

#include "gs-distrobox-oci-podman-registries.h"

/* Deliberately not a full TOML parser — containers-registries.conf files in
 * the wild (system defaults, distro drop-ins) stick to a small subset:
 * top-level `key = value`/`key = ["a", "b"]` and repeated `[[registry]]`
 * tables with flat `key = value` members. Good enough for discovery purposes
 * (same spirit as the deliberately-partial semver sort in
 * gs-distrobox-oci-registry.c — see tasks/04). Known simplifications:
 *  - only the first `location`/`prefix` seen in a `[[registry]]` table wins;
 *  - `[[registry.mirror]]` sub-tables are skipped entirely (mirrors are
 *    fallback pull sources, not registries to catalog on their own);
 *  - a `location` with a sub-path (namespace prefix, e.g.
 *    "internal.example.com/bar") is reduced to its host[:port] — we always
 *    hit /v2/_catalog at the registry root, never scoped to a namespace;
 *  - wildcard prefixes ("*.example.com") without a concrete location are
 *    skipped, there is no single host to contact.
 */

typedef struct {
	gchar    *location;
	gboolean  insecure;
	gboolean  blocked;
} RegistryEntry;

static void
registry_entry_free (RegistryEntry *entry)
{
	if (entry == NULL)
		return;
	g_free (entry->location);
	g_free (entry);
}

/* Splits a "key = value" line, stripping whitespace and surrounding quotes
 * from simple string values (`key = "value"` -> value=value). Booleans are
 * returned as their literal text ("true"/"false") for the caller to compare. */
static gboolean
split_key_value (const gchar *line, gchar **out_key, gchar **out_value)
{
	const gchar *eq = strchr (line, '=');
	gchar *key, *value;
	gsize vlen;

	if (eq == NULL)
		return FALSE;

	key = g_strstrip (g_strndup (line, eq - line));
	value = g_strstrip (g_strdup (eq + 1));

	vlen = strlen (value);
	if (vlen >= 2 && value[0] == '"' && value[vlen - 1] == '"') {
		memmove (value, value + 1, vlen - 2);
		value[vlen - 2] = '\0';
	}

	*out_key = key;
	*out_value = value;
	return TRUE;
}

/* Extracts every double-quoted substring of @text (e.g. from
 * `["a", "b"]`) and appends a copy of each to @out. */
static void
extract_quoted_strings (const gchar *text, GPtrArray *out)
{
	const gchar *p = text;

	while ((p = strchr (p, '"')) != NULL) {
		const gchar *start = p + 1;
		const gchar *end = strchr (start, '"');
		if (end == NULL)
			break;
		g_ptr_array_add (out, g_strndup (start, end - start));
		p = end + 1;
	}
}

/* Parses one registries.conf(.d entry)'s content, appending discovered
 * unqualified-search-registries hostnames to @search_registries (gchar*)
 * and [[registry]] entries to @registry_entries (RegistryEntry*). */
static void
parse_conf_content (const gchar *content, GPtrArray *search_registries, GPtrArray *registry_entries)
{
	g_auto(GStrv) lines = g_strsplit (content, "\n", -1);
	gboolean in_registry_table = FALSE;
	gboolean in_mirror = FALSE;
	gboolean in_search_array = FALSE;
	RegistryEntry *current = NULL;
	g_autoptr(GString) search_array_buf = NULL;

	for (guint i = 0; lines[i] != NULL; i++) {
		gchar *line = g_strstrip (lines[i]);
		gchar *comment = strchr (line, '#');

		if (comment != NULL)
			*comment = '\0';
		g_strchomp (line);
		if (*line == '\0')
			continue;

		if (in_search_array) {
			g_string_append_c (search_array_buf, ' ');
			g_string_append (search_array_buf, line);
			if (strchr (line, ']') != NULL) {
				extract_quoted_strings (search_array_buf->str, search_registries);
				g_string_free (g_steal_pointer (&search_array_buf), TRUE);
				in_search_array = FALSE;
			}
			continue;
		}

		if (g_str_has_prefix (line, "[[registry.mirror]]")) {
			in_mirror = TRUE;
			continue;
		}
		if (g_str_has_prefix (line, "[[registry]]")) {
			current = g_new0 (RegistryEntry, 1);
			g_ptr_array_add (registry_entries, current);
			in_registry_table = TRUE;
			in_mirror = FALSE;
			continue;
		}
		if (*line == '[') {
			/* Any other table header (incl. unknown/future ones) ends the
			 * [[registry]] table we might currently be in. */
			in_registry_table = FALSE;
			in_mirror = FALSE;
			current = NULL;
			continue;
		}

		if (g_str_has_prefix (line, "unqualified-search-registries")) {
			gchar *eq = strchr (line, '=');
			if (eq == NULL)
				continue;
			if (strchr (eq + 1, ']') != NULL) {
				extract_quoted_strings (eq + 1, search_registries);
			} else {
				search_array_buf = g_string_new (eq + 1);
				in_search_array = TRUE;
			}
			continue;
		}

		if (in_registry_table && !in_mirror && current != NULL) {
			g_autofree gchar *key = NULL;
			g_autofree gchar *value = NULL;

			if (!split_key_value (line, &key, &value))
				continue;

			if ((g_strcmp0 (key, "location") == 0 || g_strcmp0 (key, "prefix") == 0) &&
			    current->location == NULL) {
				current->location = g_strdup (value);
			} else if (g_strcmp0 (key, "insecure") == 0) {
				current->insecure = (g_strcmp0 (value, "true") == 0);
			} else if (g_strcmp0 (key, "blocked") == 0) {
				current->blocked = (g_strcmp0 (value, "true") == 0);
			}
		}
	}
}

static gint
strv_sort_cb (gconstpointer a, gconstpointer b)
{
	return g_strcmp0 (*(const gchar **) a, *(const gchar **) b);
}

/* host[:port] portion of a `location`/`prefix` value, dropping any
 * namespace sub-path (see the simplifications note above). */
static gchar *
location_host (const gchar *location)
{
	const gchar *slash = strchr (location, '/');
	return (slash != NULL) ? g_strndup (location, slash - location) : g_strdup (location);
}

static void
parse_dir_sorted (const gchar *dir_path, GPtrArray *search_registries, GPtrArray *registry_entries)
{
	g_autoptr(GDir) dir = g_dir_open (dir_path, 0, NULL);
	g_autoptr(GPtrArray) names = NULL;
	const gchar *entry;

	if (dir == NULL)
		return;

	names = g_ptr_array_new_with_free_func (g_free);
	while ((entry = g_dir_read_name (dir)) != NULL) {
		if (g_str_has_suffix (entry, ".conf"))
			g_ptr_array_add (names, g_strdup (entry));
	}
	g_ptr_array_sort (names, strv_sort_cb);

	for (guint i = 0; i < names->len; i++) {
		g_autofree gchar *path = g_build_filename (dir_path, g_ptr_array_index (names, i), NULL);
		g_autofree gchar *content = NULL;

		if (g_file_get_contents (path, &content, NULL, NULL))
			parse_conf_content (content, search_registries, registry_entries);
	}
}

GPtrArray *
gs_distrobox_oci_podman_list_registries (GPtrArray **out_explicit_registry_urls)
{
	g_autoptr(GPtrArray) search_registries = g_ptr_array_new_with_free_func (g_free);
	g_autoptr(GPtrArray) registry_entries = g_ptr_array_new_with_free_func ((GDestroyNotify) registry_entry_free);
	g_autoptr(GPtrArray) urls = g_ptr_array_new_with_free_func (g_free);
	g_autoptr(GPtrArray) explicit_urls = g_ptr_array_new_with_free_func (g_free);
	g_autoptr(GHashTable) seen_hosts = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	g_autofree gchar *user_conf = g_build_filename (g_get_user_config_dir (), "containers", "registries.conf", NULL);

	/* Per containers-registries.conf(5): a per-user config, if present,
	 * REPLACES the system config entirely rather than merging with it —
	 * mirrored here rather than concatenating both. */
	if (g_file_test (user_conf, G_FILE_TEST_EXISTS)) {
		g_autofree gchar *content = NULL;
		if (g_file_get_contents (user_conf, &content, NULL, NULL))
			parse_conf_content (content, search_registries, registry_entries);
	} else {
		g_autofree gchar *sys_content = NULL;

		if (g_file_get_contents ("/etc/containers/registries.conf", &sys_content, NULL, NULL))
			parse_conf_content (sys_content, search_registries, registry_entries);
		parse_dir_sorted ("/etc/containers/registries.conf.d", search_registries, registry_entries);
	}

	for (guint i = 0; i < registry_entries->len; i++) {
		RegistryEntry *reg = g_ptr_array_index (registry_entries, i);
		g_autofree gchar *host = NULL;

		if (reg->blocked || reg->location == NULL || strchr (reg->location, '*') != NULL)
			continue;

		host = location_host (reg->location);
		if (g_hash_table_contains (seen_hosts, host))
			continue;

		{
			gchar *url = g_strdup_printf ("%s://%s", reg->insecure ? "http" : "https", host);
			g_ptr_array_add (urls, url);
			g_ptr_array_add (explicit_urls, g_strdup (url));
		}
		g_hash_table_add (seen_hosts, g_steal_pointer (&host));
	}

	/* unqualified-search-registries entries are plain public registries
	 * (docker.io, registry.fedoraproject.org...); always reached over TLS. */
	for (guint i = 0; i < search_registries->len; i++) {
		const gchar *host = g_ptr_array_index (search_registries, i);

		if (g_hash_table_contains (seen_hosts, host))
			continue;

		g_ptr_array_add (urls, g_strdup_printf ("https://%s", host));
		g_hash_table_add (seen_hosts, g_strdup (host));
	}

	if (out_explicit_registry_urls != NULL)
		*out_explicit_registry_urls = g_steal_pointer (&explicit_urls);

	return g_steal_pointer (&urls);
}
