/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <json-glib/json-glib.h>
#include <string.h>

#include "gs-distrobox-oci-registry.h"

#define MANIFEST_ACCEPT \
	"application/vnd.oci.image.manifest.v1+json, " \
	"application/vnd.oci.image.index.v1+json, " \
	"application/vnd.docker.distribution.manifest.v2+json, " \
	"application/vnd.docker.distribution.manifest.list.v2+json"

struct _GsDistroboxOciRegistry {
	SoupSession *soup_session;  /* (not owned) */
	gchar       *registry_url;  /* no trailing slash, e.g. "http://localhost:8080" */
	GHashTable  *token_cache;   /* (owned) scope -> token, both owned strings */
};

void
gs_distrobox_oci_app_free (GsDistroboxOciApp *app)
{
	if (app == NULL)
		return;
	g_free (app->repo);
	g_free (app->tag);
	g_free (app->id);
	g_free (app->name);
	g_free (app->summary);
	g_free (app->description);
	g_free (app->icon);
	g_free (app->icon_data);
	g_free (app->screenshots);
	g_free (app->category);
	g_free (app->version);
	g_free (app->license);
	g_free (app->exec);
	g_free (app->developer);
	g_free (app->url_homepage);
	g_free (app->url_bugtracker);
	g_free (app->url_donation);
	g_free (app->url_translate);
	g_free (app->url_help);
	g_free (app->url_contact);
	g_free (app->content_rating_age);
	g_free (app->release_date);
	g_free (app->release_notes);
	g_free (app->releases);
	g_free (app);
}

gchar *
gs_distrobox_oci_app_get_image_ref (GsDistroboxOciApp *app, const gchar *registry_url)
{
	const gchar *host = strstr (registry_url, "://");
	host = (host != NULL) ? host + 3 : registry_url;
	return g_strdup_printf ("%s/%s:%s", host, app->repo, app->tag);
}

GsDistroboxOciRegistry *
gs_distrobox_oci_registry_new (SoupSession *soup_session,
                                const gchar *registry_url)
{
	GsDistroboxOciRegistry *self = g_new0 (GsDistroboxOciRegistry, 1);
	gsize len;

	self->soup_session = g_object_ref (soup_session);
	len = strlen (registry_url);
	self->registry_url = (len > 0 && registry_url[len - 1] == '/') ?
		g_strndup (registry_url, len - 1) : g_strdup (registry_url);
	self->token_cache = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);

	return self;
}

void
gs_distrobox_oci_registry_free (GsDistroboxOciRegistry *self)
{
	if (self == NULL)
		return;
	g_object_unref (self->soup_session);
	g_free (self->registry_url);
	g_hash_table_unref (self->token_cache);
	g_free (self);
}

/* Discovers and fetches an anonymous Bearer token for @scope by following
 * the WWW-Authenticate challenge returned by /v2/ (RFC-like, cf.
 * distribution-spec.oci.dev) — generic, assumes nothing specific to a
 * registry backend. No credentials are ever sent: the plugin only targets
 * registries readable anonymously (CLAUDE.md §4.4). Returns NULL
 * (without error) if the registry doesn't request Bearer auth (direct
 * public access on /v2/). */
static gchar *
authenticate (GsDistroboxOciRegistry *self, const gchar *scope, GCancellable *cancellable, GError **error)
{
	g_autoptr(SoupMessage) probe = NULL;
	g_autofree gchar *probe_url = NULL;
	g_autoptr(GBytes) probe_body = NULL;
	const gchar *challenge;
	g_autofree gchar *realm = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GUri) token_uri = NULL;
	g_autoptr(GString) query = NULL;
	g_autoptr(SoupMessage) token_msg = NULL;
	g_autoptr(GBytes) token_body = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonObject *obj;
	const gchar *token;
	gpointer cached;
	GHashTableIter iter;
	gpointer key, value;

	cached = g_hash_table_lookup (self->token_cache, scope);
	if (cached != NULL)
		return g_strdup (cached);

	probe_url = g_strdup_printf ("%s/v2/", self->registry_url);
	probe = soup_message_new ("GET", probe_url);
	probe_body = soup_session_send_and_read (self->soup_session, probe, cancellable, error);
	if (probe_body == NULL)
		return NULL;
	if (soup_message_get_status (probe) == SOUP_STATUS_OK)
		return NULL;  /* public registry */

	challenge = soup_message_headers_get_one (soup_message_get_response_headers (probe), "WWW-Authenticate");
	if (challenge == NULL || g_ascii_strncasecmp (challenge, "Bearer ", 7) != 0) {
		g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
				     "The registry requires non-Bearer authentication — "
				     "only anonymously-readable registries are supported");
		return NULL;
	}

	params = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
	{
		g_auto(GStrv) parts = g_strsplit (challenge + 7, ",", -1);
		for (guint i = 0; parts[i] != NULL; i++) {
			g_auto(GStrv) kv = g_strsplit (parts[i], "=", 2);
			if (kv[0] != NULL && kv[1] != NULL) {
				gchar *k = g_strstrip (g_strdup (kv[0]));
				gsize vlen = strlen (kv[1]);
				gchar *v = g_strdup (kv[1]);
				g_strstrip (v);
				if (vlen >= 2 && v[0] == '"')
					memmove (v, v + 1, strlen (v));
				vlen = strlen (v);
				if (vlen > 0 && v[vlen - 1] == '"')
					v[vlen - 1] = '\0';
				g_hash_table_insert (params, k, v);
			}
		}
	}

	realm = g_strdup (g_hash_table_lookup (params, "realm"));
	if (realm == NULL) {
		g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
				     "WWW-Authenticate Bearer challenge without a realm");
		return NULL;
	}
	g_hash_table_remove (params, "realm");
	g_hash_table_insert (params, g_strdup ("scope"), g_strdup (scope));

	query = g_string_new (realm);
	g_string_append_c (query, '?');
	g_hash_table_iter_init (&iter, params);
	{
		gboolean first = TRUE;
		while (g_hash_table_iter_next (&iter, &key, &value)) {
			g_autofree gchar *ek = g_uri_escape_string (key, NULL, FALSE);
			g_autofree gchar *ev = g_uri_escape_string (value, NULL, FALSE);
			if (!first)
				g_string_append_c (query, '&');
			g_string_append_printf (query, "%s=%s", ek, ev);
			first = FALSE;
		}
	}

	token_msg = soup_message_new ("GET", query->str);
	token_body = soup_session_send_and_read (self->soup_session, token_msg, cancellable, error);
	if (token_body == NULL)
		return NULL;
	if (soup_message_get_status (token_msg) != SOUP_STATUS_OK) {
		g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
			    "Failed to fetch token (%u) from %s",
			    soup_message_get_status (token_msg), realm);
		return NULL;
	}

	parser = json_parser_new ();
	if (!json_parser_load_from_data (parser, g_bytes_get_data (token_body, NULL),
					 g_bytes_get_size (token_body), error))
		return NULL;
	obj = json_node_get_object (json_parser_get_root (parser));
	token = json_object_has_member (obj, "token") ?
		json_object_get_string_member (obj, "token") :
		json_object_get_string_member (obj, "access_token");
	if (token == NULL) {
		g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
				     "Token endpoint response without a 'token' field");
		return NULL;
	}

	g_hash_table_insert (self->token_cache, g_strdup (scope), g_strdup (token));
	return g_strdup (token);
}

static GBytes *
registry_get (GsDistroboxOciRegistry *self, const gchar *path, const gchar *scope,
               const gchar *accept, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *token = NULL;
	g_autofree gchar *url = g_strdup_printf ("%s%s", self->registry_url, path);
	g_autoptr(SoupMessage) msg = NULL;
	g_autoptr(GBytes) body = NULL;

	token = authenticate (self, scope, cancellable, error);
	if (token == NULL && *error != NULL)
		return NULL;

	msg = soup_message_new ("GET", url);
	if (accept != NULL)
		soup_message_headers_replace (soup_message_get_request_headers (msg), "Accept", accept);
	if (token != NULL) {
		g_autofree gchar *auth_header = g_strdup_printf ("Bearer %s", token);
		soup_message_headers_replace (soup_message_get_request_headers (msg), "Authorization", auth_header);
	}

	body = soup_session_send_and_read (self->soup_session, msg, cancellable, error);
	if (body == NULL)
		return NULL;
	if (soup_message_get_status (msg) >= 300) {
		g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
			    "GET %s: HTTP %u", path, soup_message_get_status (msg));
		return NULL;
	}
	return g_steal_pointer (&body);
}

gchar **
gs_distrobox_oci_registry_list_repositories (GsDistroboxOciRegistry *self, GCancellable *cancellable, GError **error)
{
	g_autoptr(GBytes) body = registry_get (self, "/v2/_catalog", "registry:catalog:*", NULL, cancellable, error);
	g_autoptr(JsonParser) parser = NULL;
	JsonObject *obj;
	JsonArray *repos;
	g_autoptr(GPtrArray) out = NULL;

	if (body == NULL)
		return NULL;

	parser = json_parser_new ();
	if (!json_parser_load_from_data (parser, g_bytes_get_data (body, NULL), g_bytes_get_size (body), error))
		return NULL;

	obj = json_node_get_object (json_parser_get_root (parser));
	repos = json_object_has_member (obj, "repositories") ?
		json_object_get_array_member (obj, "repositories") : NULL;
	out = g_ptr_array_new ();
	for (guint i = 0; repos != NULL && i < json_array_get_length (repos); i++)
		g_ptr_array_add (out, g_strdup (json_array_get_string_element (repos, i)));
	g_ptr_array_add (out, NULL);

	return (gchar **) g_ptr_array_free (g_steal_pointer (&out), FALSE);
}

gchar **
gs_distrobox_oci_registry_list_tags (GsDistroboxOciRegistry *self, const gchar *repo,
                                      GCancellable *cancellable, GError **error)
{
	g_autofree gchar *path = g_strdup_printf ("/v2/%s/tags/list", repo);
	g_autofree gchar *scope = g_strdup_printf ("repository:%s:pull", repo);
	g_autoptr(GBytes) body = registry_get (self, path, scope, NULL, cancellable, error);
	g_autoptr(JsonParser) parser = NULL;
	JsonObject *obj;
	JsonArray *tags;
	g_autoptr(GPtrArray) out = NULL;

	if (body == NULL)
		return NULL;

	parser = json_parser_new ();
	if (!json_parser_load_from_data (parser, g_bytes_get_data (body, NULL), g_bytes_get_size (body), error))
		return NULL;

	obj = json_node_get_object (json_parser_get_root (parser));
	tags = json_object_has_member (obj, "tags") ? json_object_get_array_member (obj, "tags") : NULL;
	out = g_ptr_array_new ();
	for (guint i = 0; tags != NULL && i < json_array_get_length (tags); i++)
		g_ptr_array_add (out, g_strdup (json_array_get_string_element (tags, i)));
	g_ptr_array_add (out, NULL);

	return (gchar **) g_ptr_array_free (g_steal_pointer (&out), FALSE);
}

/* An index pointing to an index this many levels deep has no legitimate use;
 * bounds the recursion below against a malicious or misconfigured registry
 * (e.g. a self-referencing index) blowing the worker thread's stack. */
#define MAX_MANIFEST_INDEX_DEPTH 8

/* Resolves a manifest, recursively following a multi-platform (buildx)
 * index down to a concrete image manifest. Never downloads the layers,
 * only the manifest's own JSON. */
static JsonObject *
get_manifest (GsDistroboxOciRegistry *self, const gchar *repo, const gchar *ref, guint depth,
              JsonParser **out_parser, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *path = g_strdup_printf ("/v2/%s/manifests/%s", repo, ref);
	g_autofree gchar *scope = g_strdup_printf ("repository:%s:pull", repo);
	g_autoptr(GBytes) body = registry_get (self, path, scope, MANIFEST_ACCEPT, cancellable, error);
	g_autoptr(JsonParser) parser = NULL;
	JsonObject *obj;
	const gchar *media_type;

	if (body == NULL)
		return NULL;

	parser = json_parser_new ();
	if (!json_parser_load_from_data (parser, g_bytes_get_data (body, NULL), g_bytes_get_size (body), error))
		return NULL;
	obj = json_node_get_object (json_parser_get_root (parser));

	media_type = json_object_has_member (obj, "mediaType") ? json_object_get_string_member (obj, "mediaType") : "";
	if (g_strcmp0 (media_type, "application/vnd.oci.image.index.v1+json") == 0 ||
	    g_strcmp0 (media_type, "application/vnd.docker.distribution.manifest.list.v2+json") == 0) {
		JsonArray *manifests;

		if (depth >= MAX_MANIFEST_INDEX_DEPTH) {
			g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
				    "Manifest index nesting too deep for %s:%s", repo, ref);
			return NULL;
		}

		manifests = json_object_get_array_member (obj, "manifests");
		for (guint i = 0; i < json_array_get_length (manifests); i++) {
			JsonObject *entry = json_array_get_object_element (manifests, i);
			JsonObject *platform = json_object_has_member (entry, "platform") ?
				json_object_get_object_member (entry, "platform") : NULL;
			const gchar *arch = (platform != NULL && json_object_has_member (platform, "architecture")) ?
				json_object_get_string_member (platform, "architecture") : NULL;
			if (arch != NULL && g_strcmp0 (arch, "unknown") != 0) {
				return get_manifest (self, repo, json_object_get_string_member (entry, "digest"), depth + 1,
						     out_parser, cancellable, error);
			}
		}
		g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
			    "Index without a usable platform manifest for %s:%s", repo, ref);
		return NULL;
	}

	*out_parser = g_steal_pointer (&parser);
	return obj;
}

GsDistroboxOciApp *
gs_distrobox_oci_registry_get_app_metadata (GsDistroboxOciRegistry *self, const gchar *repo, const gchar *tag,
                                             GCancellable *cancellable, GError **error)
{
	g_autoptr(JsonParser) manifest_parser = NULL;
	JsonObject *manifest;
	const gchar *config_digest;
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *scope = NULL;
	g_autoptr(GBytes) config_body = NULL;
	g_autoptr(JsonParser) config_parser = NULL;
	JsonObject *config_root, *config, *labels;
	g_autoptr(GsDistroboxOciApp) app = NULL;
	GList *members, *l;

	manifest = get_manifest (self, repo, tag, 0, &manifest_parser, cancellable, error);
	if (manifest == NULL)
		return NULL;

	if (!json_object_has_member (manifest, "config")) {
		g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "Manifest without config for %s:%s", repo, tag);
		return NULL;
	}
	config_digest = json_object_get_string_member (json_object_get_object_member (manifest, "config"), "digest");

	config_path = g_strdup_printf ("/v2/%s/blobs/%s", repo, config_digest);
	scope = g_strdup_printf ("repository:%s:pull", repo);
	config_body = registry_get (self, config_path, scope, NULL, cancellable, error);
	if (config_body == NULL)
		return NULL;

	config_parser = json_parser_new ();
	if (!json_parser_load_from_data (config_parser, g_bytes_get_data (config_body, NULL),
					 g_bytes_get_size (config_body), error))
		return NULL;
	config_root = json_node_get_object (json_parser_get_root (config_parser));
	config = json_object_has_member (config_root, "config") ?
		json_object_get_object_member (config_root, "config") : NULL;
	labels = (config != NULL && json_object_has_member (config, "Labels")) ?
		json_object_get_object_member (config, "Labels") : NULL;

	app = g_new0 (GsDistroboxOciApp, 1);
	app->repo = g_strdup (repo);
	app->tag = g_strdup (tag);

	if (labels != NULL) {
		members = json_object_get_members (labels);
		for (l = members; l != NULL; l = l->next) {
			const gchar *key = l->data;
			const gchar *value;
			gchar **field;

			if (!g_str_has_prefix (key, DISTROBOX_OCI_LABEL_PREFIX))
				continue;
			value = json_object_get_string_member (labels, key);
			key += strlen (DISTROBOX_OCI_LABEL_PREFIX);

			if (g_strcmp0 (key, "id") == 0) field = &app->id;
			else if (g_strcmp0 (key, "name") == 0) field = &app->name;
			else if (g_strcmp0 (key, "summary") == 0) field = &app->summary;
			else if (g_strcmp0 (key, "description") == 0) field = &app->description;
			else if (g_strcmp0 (key, "icon") == 0) field = &app->icon;
			else if (g_strcmp0 (key, "icon-data") == 0) field = &app->icon_data;
			else if (g_strcmp0 (key, "screenshots") == 0) field = &app->screenshots;
			else if (g_strcmp0 (key, "category") == 0) field = &app->category;
			else if (g_strcmp0 (key, "version") == 0) field = &app->version;
			else if (g_strcmp0 (key, "license") == 0) field = &app->license;
			else if (g_strcmp0 (key, "exec") == 0) field = &app->exec;
			else if (g_strcmp0 (key, "developer") == 0) field = &app->developer;
			else if (g_strcmp0 (key, "url-homepage") == 0) field = &app->url_homepage;
			else if (g_strcmp0 (key, "url-bugtracker") == 0) field = &app->url_bugtracker;
			else if (g_strcmp0 (key, "url-donation") == 0) field = &app->url_donation;
			else if (g_strcmp0 (key, "url-translate") == 0) field = &app->url_translate;
			else if (g_strcmp0 (key, "url-help") == 0) field = &app->url_help;
			else if (g_strcmp0 (key, "url-contact") == 0) field = &app->url_contact;
			else if (g_strcmp0 (key, "content-rating-age") == 0) field = &app->content_rating_age;
			else if (g_strcmp0 (key, "release-date") == 0) field = &app->release_date;
			else if (g_strcmp0 (key, "release-notes") == 0) field = &app->release_notes;
			else if (g_strcmp0 (key, "releases") == 0) field = &app->releases;
			else continue;

			*field = g_strdup (value);
		}
		g_list_free (members);
	}

	return g_steal_pointer (&app);
}

/* Compares two dot/dash-separated version components. Pure-digit
 * components are compared numerically (so "10" > "9"); anything else
 * falls back to a plain lexicographic comparison. Returns <0, 0, >0
 * like strcmp. */
static gint
distrobox_oci_version_component_compare (const gchar *a, const gchar *b)
{
	gboolean a_numeric = *a != '\0';
	gboolean b_numeric = *b != '\0';

	for (const gchar *p = a; a_numeric && *p != '\0'; p++)
		a_numeric = g_ascii_isdigit (*p);
	for (const gchar *p = b; b_numeric && *p != '\0'; p++)
		b_numeric = g_ascii_isdigit (*p);

	if (a_numeric && b_numeric) {
		guint64 na = g_ascii_strtoull (a, NULL, 10);
		guint64 nb = g_ascii_strtoull (b, NULL, 10);
		return (na > nb) - (na < nb);
	}

	return g_strcmp0 (a, b);
}

/* Compares two version-like tags (e.g. "10.0", "0.4.21-2") component by
 * component, splitting on '.' and '-'. This is *not* a full SemVer
 * precedence implementation: pre-release suffixes such as "1.0.0-rc.1"
 * are not specially ordered relative to "1.0.0" (the extra "rc"/"1"
 * components just make the pre-release tag sort as *greater*, the
 * opposite of SemVer precedence). Good enough for this POC — see
 * tasks/04-semantic-version-sort.md. Returns <0, 0, >0 like strcmp. */
static gint
distrobox_oci_tag_version_compare (const gchar *tag_a, const gchar *tag_b)
{
	g_auto(GStrv) parts_a = g_strsplit_set (tag_a, ".-", -1);
	g_auto(GStrv) parts_b = g_strsplit_set (tag_b, ".-", -1);
	guint i;

	for (i = 0; parts_a[i] != NULL && parts_b[i] != NULL; i++) {
		gint cmp = distrobox_oci_version_component_compare (parts_a[i], parts_b[i]);
		if (cmp != 0)
			return cmp;
	}

	/* Shared prefix is equal: fewer components sorts first
	 * (e.g. "1.2" < "1.2.0"). */
	if (parts_a[i] == NULL && parts_b[i] == NULL)
		return 0;
	return parts_a[i] == NULL ? -1 : 1;
}

GPtrArray *
gs_distrobox_oci_registry_list_apps (GsDistroboxOciRegistry *self, GCancellable *cancellable, GError **error)
{
	g_auto(GStrv) repos = NULL;
	g_autoptr(GPtrArray) apps = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_distrobox_oci_app_free);

	repos = gs_distrobox_oci_registry_list_repositories (self, cancellable, error);
	if (repos == NULL)
		return NULL;

	for (guint i = 0; repos[i] != NULL; i++) {
		g_auto(GStrv) tags = NULL;
		g_autoptr(GError) local_error = NULL;
		const gchar *tag;
		GsDistroboxOciApp *app;

		tags = gs_distrobox_oci_registry_list_tags (self, repos[i], cancellable, &local_error);
		if (tags == NULL || tags[0] == NULL) {
			g_debug ("distrobox-oci: skip repo '%s' (%s)", repos[i],
				local_error ? local_error->message : "no tags");
			continue;
		}

		/* Elect the "most recent" tag using a component-wise numeric
		 * comparison (see distrobox_oci_tag_version_compare), not a
		 * plain lexicographic one — otherwise e.g. "10.0" would lose
		 * to "2.0". "latest" is a floating, mutable pointer on most
		 * registries rather than a real version, so it is deliberately
		 * excluded from the comparison and only used as a last resort
		 * when the repo has no other tag at all. */
		tag = NULL;
		for (guint j = 0; tags[j] != NULL; j++) {
			if (g_strcmp0 (tags[j], "latest") == 0)
				continue;
			if (tag == NULL || distrobox_oci_tag_version_compare (tags[j], tag) > 0)
				tag = tags[j];
		}
		if (tag == NULL)
			tag = tags[0];

		app = gs_distrobox_oci_registry_get_app_metadata (self, repos[i], tag, cancellable, &local_error);
		if (app == NULL || app->id == NULL) {
			g_debug ("distrobox-oci: skip repo '%s:%s' — not a distrobox-oci app (%s)",
				repos[i], tag, local_error ? local_error->message : "id label missing");
			g_clear_pointer (&app, gs_distrobox_oci_app_free);
			continue;
		}

		g_ptr_array_add (apps, app);
	}

	return g_steal_pointer (&apps);
}
