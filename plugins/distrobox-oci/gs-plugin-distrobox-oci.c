/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * GNOME Software plugin for applications packaged as OCI images and
 * installed via distrobox. See /CLAUDE.md at the repository root for the
 * context and architecture decisions (io.distrobox.app.* labels,
 * installation flow, etc.)
 *
 * The registry is queried via the standard Docker Registry HTTP V2 API
 * (gs-distrobox-oci-registry.c) — no dependency on a proprietary Pulp
 * API, which allows targeting Harbor, Quay, Docker Registry or Pulp
 * indifferently (CLAUDE.md §4.2).
 */

#include "config.h"

#include <errno.h>

#include <gio/gdesktopappinfo.h>
#include <glib/gi18n.h>
#include <glib/gstdio.h>
#include <gnome-software.h>

#include "gs-distrobox-oci-podman-registries.h"
#include "gs-distrobox-oci-registry.h"
#include "gs-plugin-distrobox-oci.h"

#define SETTINGS_SCHEMA_ID "org.gnome.Software.Plugin.DistroboxOci"
#define METADATA_IMAGE_REF     "distrobox-oci::image-ref"
#define METADATA_CONTAINER     "distrobox-oci::container"
#define METADATA_EXEC          "distrobox-oci::exec"
#define METADATA_ICON          "distrobox-oci::icon"
#define METADATA_ICON_DATA     "distrobox-oci::icon-data"
/* Set on the repository-kind GsApp only (create_repository_app), so
 * enable_repository_async/disable_repository_async can recover which
 * discovered registry URL a given repository entry stands for without
 * re-deriving it from the app id. */
#define METADATA_REGISTRY_URL  "distrobox-oci::registry-url"

struct _GsPluginDistroboxOci {
	GsPlugin      parent;

	SoupSession  *soup_session;  /* (owned) */
	GSettings    *settings;      /* (owned) */
};

G_DEFINE_TYPE (GsPluginDistroboxOci, gs_plugin_distrobox_oci, GS_TYPE_PLUGIN)

static void
gs_plugin_distrobox_oci_init (GsPluginDistroboxOci *self)
{
	GsPlugin *plugin = GS_PLUGIN (self);

	/* We populate full GsApp objects ourselves (no AppStream composition
	 * for this POC, see CLAUDE.md §4.3) so we don't need to depend on the
	 * appstream plugin for refine, but we let it run before us to stay
	 * consistent with the convention of the other source plugins. */
	gs_plugin_add_rule (plugin, GS_PLUGIN_RULE_RUN_AFTER, "appstream");
}

static void
gs_plugin_distrobox_oci_dispose (GObject *object)
{
	GsPluginDistroboxOci *self = GS_PLUGIN_DISTROBOX_OCI (object);

	g_clear_object (&self->soup_session);
	g_clear_object (&self->settings);

	G_OBJECT_CLASS (gs_plugin_distrobox_oci_parent_class)->dispose (object);
}

/* --- setup --- */

static void
gs_plugin_distrobox_oci_setup_async (GsPlugin            *plugin,
                                      GCancellable        *cancellable,
                                      GAsyncReadyCallback  callback,
                                      gpointer             user_data)
{
	GsPluginDistroboxOci *self = GS_PLUGIN_DISTROBOX_OCI (plugin);
	g_autoptr(GTask) task = NULL;

	task = g_task_new (plugin, cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_distrobox_oci_setup_async);

	self->soup_session = gs_build_soup_session ();
	self->settings = g_settings_new (SETTINGS_SCHEMA_ID);

	g_task_return_boolean (task, TRUE);
}

static gboolean
gs_plugin_distrobox_oci_setup_finish (GsPlugin *plugin, GAsyncResult *result, GError **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

/* --- common helpers --- */

/* Stable, opaque cache/app id for the repository-kind GsApp representing a
 * given discovered registry (create_repository_app) — one entry per
 * registry (CLAUDE.md §4.4), keyed on the URL itself since that is already
 * unique and stable across list_apps calls (podman's config on disk doesn't
 * change from one call to the next within a session). */
static gchar *
registry_app_id_for_url (const gchar *registry_url)
{
	return g_strdup_printf ("distrobox-oci:%s", registry_url);
}

static gchar *
registry_url_host (const gchar *registry_url)
{
	const gchar *host = strstr (registry_url, "://");
	return g_strdup (host != NULL ? host + 3 : registry_url);
}

/* Whether a discovered registry (as opposed to the registries themselves,
 * which are discovered from podman's own config, not stored here — CLAUDE.md
 * §4.4) is enabled, in either of two modes selected by the
 * all-registries-disabled GSettings key:
 *  - denylist mode (default, all-registries-disabled=false): every
 *    discovered registry is enabled unless listed in disabled-registries —
 *    a user can turn one off from the "Software Repositories" dialog without
 *    editing containers-registries.conf;
 *  - allowlist mode (all-registries-disabled=true): every discovered
 *    registry is disabled *except* those listed in enabled-registries — for
 *    locking the store down to a specific set (e.g. only the local dev
 *    registry, none of the public unqualified-search-registries pulled in
 *    by §4.4) without having to touch podman's own config either. */
static gboolean
is_registry_url_enabled (GsPluginDistroboxOci *self, const gchar *registry_url)
{
	if (g_settings_get_boolean (self->settings, "all-registries-disabled")) {
		g_auto(GStrv) enabled = g_settings_get_strv (self->settings, "enabled-registries");
		return enabled != NULL && g_strv_contains ((const gchar * const *) enabled, registry_url);
	}

	{
		g_auto(GStrv) disabled = g_settings_get_strv (self->settings, "disabled-registries");
		return disabled == NULL || !g_strv_contains ((const gchar * const *) disabled, registry_url);
	}
}

/* Backend of enable_repository_async/disable_repository_async: adds/removes
 * @registry_url from whichever of the two lists above is currently active
 * (denylist or allowlist, per all-registries-disabled), so toggling a
 * repository from the UI does the right thing regardless of which mode is
 * configured. */
static void
set_registry_url_enabled (GsPluginDistroboxOci *self, const gchar *registry_url, gboolean enable)
{
	gboolean allowlist_mode = g_settings_get_boolean (self->settings, "all-registries-disabled");
	const gchar *key = allowlist_mode ? "enabled-registries" : "disabled-registries";
	/* In allowlist mode, "enable" means *add* to enabled-registries; in
	 * denylist mode, "enable" means *remove* from disabled-registries —
	 * opposite membership operations for the same @enable value. */
	gboolean add_to_list = allowlist_mode ? enable : !enable;
	g_auto(GStrv) current = g_settings_get_strv (self->settings, key);
	g_autoptr(GPtrArray) updated = g_ptr_array_new_with_free_func (g_free);

	for (guint i = 0; current != NULL && current[i] != NULL; i++) {
		if (g_strcmp0 (current[i], registry_url) != 0)
			g_ptr_array_add (updated, g_strdup (current[i]));
	}
	if (add_to_list)
		g_ptr_array_add (updated, g_strdup (registry_url));
	g_ptr_array_add (updated, NULL);

	g_settings_set_strv (self->settings, key, (const gchar * const *) updated->pdata);
}

/* GsApp of kind AS_COMPONENT_KIND_REPOSITORY representing one registry
 * discovered from podman's config, shown in the "Software Repositories"
 * dialog (tasks/07-expose-registry-as-repository.md). Mirrors the pattern
 * in plugins/flatpak/gs-flatpak-utils.c:gs_flatpak_app_new_from_remote() —
 * state INSTALLED means "enabled", AVAILABLE means "disabled", backed here
 * by is_registry_url_enabled() (disabled-registries denylist or
 * enabled-registries allowlist, depending on all-registries-disabled)
 * rather than a real remote object.
 * Reuses the plugin cache like list_apps_thread_cb, keyed by
 * registry_app_id_for_url(), so repeated calls (dialog refresh,
 * enable/disable) mutate the same instance the UI already holds a
 * reference to. */
static GsApp *
create_repository_app (GsPluginDistroboxOci *self, const gchar *registry_url)
{
	GsPlugin *plugin = GS_PLUGIN (self);
	g_autofree gchar *app_id = registry_app_id_for_url (registry_url);
	g_autofree gchar *host = registry_url_host (registry_url);
	g_autoptr(GsApp) app = gs_plugin_cache_lookup (plugin, app_id);

	if (app == NULL) {
		app = gs_app_new (app_id);
		gs_plugin_cache_add (plugin, app_id, app);
	}

	gs_app_set_management_plugin (app, plugin);
	gs_app_set_kind (app, AS_COMPONENT_KIND_REPOSITORY);
	gs_app_set_scope (app, AS_COMPONENT_SCOPE_USER);
	gs_app_add_quirk (app, GS_APP_QUIRK_NOT_LAUNCHABLE);
	gs_app_set_name (app, GS_APP_QUALITY_NORMAL, host);
	gs_app_set_summary (app, GS_APP_QUALITY_NORMAL,
	                    _("OCI registry discovered from the Podman configuration on this host"));
	gs_app_set_url (app, AS_URL_KIND_HOMEPAGE, registry_url);
	gs_app_set_origin_ui (app, _("Apps"));
	gs_app_set_size_download (app, GS_SIZE_TYPE_UNKNOWABLE, 0);
	gs_app_set_metadata (app, METADATA_REGISTRY_URL, registry_url);
	gs_app_set_state (app, is_registry_url_enabled (self, registry_url) ?
	                  GS_APP_STATE_INSTALLED : GS_APP_STATE_AVAILABLE);

	return g_steal_pointer (&app);
}

/* A distrobox container already exported on the host has its .desktop
 * under ~/.local/share/applications/<container>-*.desktop (name given by
 * distrobox-export --app, see CLAUDE.md §4.5). We rely solely on that to
 * decide whether an app is "installed" — never a `distrobox`/`docker` call
 * just to list, that would be too costly for populating the store. */
static gchar *
find_exported_desktop_path (const gchar *container)
{
	g_autofree gchar *applications_dir = g_build_filename (g_get_user_data_dir (), "applications", NULL);
	g_autofree gchar *prefix = g_strdup_printf ("%s-", container);
	g_autoptr(GDir) dir = NULL;
	const gchar *entry;

	dir = g_dir_open (applications_dir, 0, NULL);
	if (dir == NULL)
		return NULL;

	while ((entry = g_dir_read_name (dir)) != NULL) {
		if (g_str_has_prefix (entry, prefix))
			return g_build_filename (applications_dir, entry, NULL);
	}
	return NULL;
}

/* --- installed-ref marker (tasks/12-update-apps-flow.md) ---
 *
 * gs_app_set_from_oci() always populates METADATA_IMAGE_REF from the
 * registry's currently-elected tag (most recent per
 * distrobox_oci_tag_version_compare), regardless of what a given app was
 * actually installed against — there is otherwise no notion of "installed
 * version" distinct from "catalog version" at all. To detect that an update
 * is available, and to survive a GNOME Software restart (GsApp metadata
 * does not), the image ref an install/update actually succeeded with is
 * recorded in a small on-disk marker, one flat file per container, mirroring
 * find_exported_desktop_path()'s filesystem-derived (not memory-derived)
 * notion of "installed". */

static gchar *
installed_ref_marker_path (const gchar *container)
{
	g_autofree gchar *dir = g_build_filename (g_get_user_data_dir (), "distrobox-oci", "installed", NULL);
	return g_build_filename (dir, container, NULL);
}

/* Marker format is deliberately a plain two-line text file (image ref, then
 * version) rather than a key file — same "no more parsing than the use case
 * needs" bias as the registries.conf reader (CLAUDE.md §4.4). Returns FALSE
 * (with both out params cleared) if no marker exists yet, e.g. an app
 * installed by a previous version of this plugin, before this marker
 * existed — treated as "no known previous version", not as an error. */
static gboolean
read_installed_ref_marker (const gchar *container, gchar **out_image_ref, gchar **out_version)
{
	g_autofree gchar *path = installed_ref_marker_path (container);
	g_autofree gchar *contents = NULL;
	g_auto(GStrv) lines = NULL;

	*out_image_ref = NULL;
	*out_version = NULL;

	if (!g_file_get_contents (path, &contents, NULL, NULL))
		return FALSE;

	lines = g_strsplit (contents, "\n", 2);
	if (lines[0] == NULL || *lines[0] == '\0')
		return FALSE;

	*out_image_ref = g_strdup (lines[0]);
	/* g_strsplit(..., 2) only splits on the *first* '\n', so lines[1] is
	 * "version\n" (the marker's own trailing newline, written by
	 * write_installed_ref_marker() below) rather than a bare version —
	 * g_strchomp() it off, otherwise it leaks into gs_app_set_version()
	 * and shows up as a stray newline in the store. */
	if (lines[1] != NULL && *g_strchomp (lines[1]) != '\0')
		*out_version = g_strdup (lines[1]);
	return TRUE;
}

static void
write_installed_ref_marker (const gchar *container, const gchar *image_ref, const gchar *version)
{
	g_autofree gchar *path = installed_ref_marker_path (container);
	g_autofree gchar *dir = g_path_get_dirname (path);
	g_autofree gchar *contents = g_strdup_printf ("%s\n%s\n", image_ref, version != NULL ? version : "");
	g_autoptr(GError) local_error = NULL;

	if (g_mkdir_with_parents (dir, 0700) != 0) {
		g_warning ("distrobox-oci: failed to create '%s': %s", dir, g_strerror (errno));
		return;
	}
	if (!g_file_set_contents (path, contents, -1, &local_error))
		g_warning ("distrobox-oci: failed to write installed-ref marker for '%s': %s",
		           container, local_error->message);
}

static void
remove_installed_ref_marker (const gchar *container)
{
	g_autofree gchar *path = installed_ref_marker_path (container);
	g_unlink (path);
}

/* The real (high-resolution) icon is only available without pulling layers
 * once the app is installed: distrobox-export automatically copies it to
 * the host under the same basename as the io.distrobox.app.icon label (see
 * CLAUDE.md §4.3/§4.5, validated in practice) — we use it in priority when
 * present. Before install, we fall back to the io.distrobox.app.icon-data
 * label (PNG ≤128×128 base64-encoded, see CLAUDE.md §4.3): like the other
 * io.distrobox.app.* labels, it is already fetched with the config blob
 * when populating the catalog, so no extra network call is needed to show
 * it in the store before install (cf. gs-flatpak.c:gs_flatpak_create_new —
 * same pattern for icons embedded in flatpak bundles). Generic icon as a
 * last resort. Called both at initial GsApp population and right after a
 * successful install/uninstall, to refresh the icon on the object already
 * in memory on the GNOME Software side (see install_one_app/uninstall_one_app:
 * without this the icon stays stale until the next list_apps). */
static void
update_app_icon (GsApp *app)
{
	const gchar *icon_label = gs_app_get_metadata_item (app, METADATA_ICON);
	const gchar *icon_data_b64 = gs_app_get_metadata_item (app, METADATA_ICON_DATA);

	gs_app_remove_all_icons (app);

	if (icon_label != NULL) {
		g_autofree gchar *icon_basename = g_path_get_basename (icon_label);
		g_autofree gchar *icon_path = g_build_filename (g_get_user_data_dir (), "icons", icon_basename, NULL);
		if (g_file_test (icon_path, G_FILE_TEST_EXISTS)) {
			g_autoptr(GFile) icon_file = g_file_new_for_path (icon_path);
			g_autoptr(GIcon) icon = g_file_icon_new (icon_file);
			/* gs_app_get_icon_for_size() ignores any icon of unknown
			 * width (0) that isn't a GThemedIcon (gs-app.c) — without
			 * this the real icon is silently discarded in favor of the
			 * generic fallback regardless of the requested size. We
			 * don't know the file's actual size here without decoding
			 * it; exported icons are high-resolution (see CLAUDE.md
			 * §4.3), so a high value covers all sizes requested by the
			 * UI. */
			gs_icon_set_width (icon, 512);
			gs_icon_set_height (icon, 512);
			gs_app_add_icon (app, icon);
			return;
		}
	}

	if (icon_data_b64 != NULL && *icon_data_b64 != '\0') {
		guchar *raw;
		gsize raw_len = 0;

		raw = g_base64_decode (icon_data_b64, &raw_len);
		if (raw != NULL && raw_len > 0) {
			g_autoptr(GBytes) bytes = g_bytes_new_take (raw, raw_len);
			g_autoptr(GIcon) icon = g_bytes_icon_new (bytes);
			/* Size imposed by convention (§4.3) rather than decoded,
			 * to keep icon-data a simple text label to parse. */
			gs_icon_set_width (icon, 128);
			gs_icon_set_height (icon, 128);
			gs_app_add_icon (app, icon);
			return;
		}
		g_free (raw);
	}

	{
		g_autoptr(GIcon) icon = g_themed_icon_new ("package-x-generic");
		gs_app_add_icon (app, icon);
	}
}

/* io.distrobox.app.screenshots is a comma-separated list of image URLs
 * (CLAUDE.md §4.3). Blank entries (empty label, stray commas) are skipped
 * silently rather than producing a broken AsScreenshot. The first URL is
 * marked as the default screenshot, as required by AppStream so the store
 * has a single image to lead with (see gs-appstream.c / gs-plugin-fwupd.c
 * for the same convention). */
static void
add_app_screenshots (GsApp *app, const gchar *screenshots_label)
{
	g_auto(GStrv) urls = NULL;

	if (screenshots_label == NULL || *screenshots_label == '\0')
		return;

	urls = g_strsplit (screenshots_label, ",", -1);
	for (guint i = 0; urls[i] != NULL; i++) {
		g_autofree gchar *url = g_strstrip (g_strdup (urls[i]));
		g_autoptr(AsScreenshot) screenshot = NULL;
		g_autoptr(AsImage) image = NULL;

		if (*url == '\0')
			continue;

		screenshot = as_screenshot_new ();
		as_screenshot_set_kind (screenshot, gs_app_get_screenshots (app)->len == 0 ?
					AS_SCREENSHOT_KIND_DEFAULT : AS_SCREENSHOT_KIND_EXTRA);
		image = as_image_new ();
		as_image_set_kind (image, AS_IMAGE_KIND_SOURCE);
		as_image_set_url (image, url);
		as_screenshot_add_image (screenshot, image);
		gs_app_add_screenshot (app, screenshot);
	}

	if (gs_app_get_screenshots (app)->len > 0)
		gs_app_add_kudo (app, GS_APP_KUDO_HAS_SCREENSHOTS);
}

/* io.distrobox.app.releases (CLAUDE.md §4.3) is the version history a
 * classic Flatpak metainfo.xml would carry as several <release> elements —
 * shown in the details page's version-history list and its "see more"
 * dialog (gs-app-version-history-dialog.c). Format: ';'-separated entries,
 * each "version|date|notes" (date and notes optional), expected **newest
 * first** — gs-details-page.c/gs-app-version-history-dialog.c both treat
 * index 0 of the array as the latest release. Pipe rather than comma as the
 * field separator so notes text can itself contain commas; a raw pipe
 * inside notes still breaks parsing, same class of simplification as the
 * comma-separated screenshots list above. Malformed/incomplete entries
 * (missing version) are skipped silently rather than aborting the whole
 * list. */
static void
add_app_version_history (GsApp *app, const gchar *releases_label)
{
	g_auto(GStrv) entries = NULL;
	g_autoptr(GPtrArray) releases = NULL; /* (element-type AsRelease) */

	if (releases_label == NULL || *releases_label == '\0')
		return;

	releases = g_ptr_array_new_with_free_func (g_object_unref);
	entries = g_strsplit (releases_label, ";", -1);
	for (guint i = 0; entries[i] != NULL; i++) {
		g_auto(GStrv) fields = g_strsplit (entries[i], "|", 3);
		g_autoptr(AsRelease) release = NULL;
		g_autofree gchar *version = fields[0] != NULL ? g_strstrip (g_strdup (fields[0])) : NULL;

		if (version == NULL || *version == '\0')
			continue;

		release = as_release_new ();
		as_release_set_version (release, version);
		if (fields[1] != NULL && *g_strstrip (fields[1]) != '\0')
			as_release_set_date (release, fields[1]);
		if (fields[1] != NULL && fields[2] != NULL && *g_strstrip (fields[2]) != '\0')
			as_release_set_description (release, fields[2], NULL);

		g_ptr_array_add (releases, g_steal_pointer (&release));
	}

	if (releases->len > 0)
		gs_app_set_version_history (app, releases);
}

/* Apps installed by this plugin run in a distrobox container that shares
 * the host $HOME (read/write), X11/Wayland display and, in the common case,
 * the host network namespace — i.e. no sandboxing at all, equivalent to a
 * native .desktop launched directly on the host (CLAUDE.md §4.6/task 08).
 * Reported explicitly via GS_APP_PERMISSIONS_FLAGS_ESCAPE_SANDBOX rather
 * than left as unknown (permissions == NULL): unlike the RPM/DEB case that
 * fallback exists for (see the FIXME in gs-app-context-bar.c), this plugin
 * *knows* exactly what access the app has, so it can tell the user
 * precisely instead of falling back to a generic "provided by a third
 * party" warning. */
static GsAppPermissions *
build_unsandboxed_permissions (void)
{
	GsAppPermissions *permissions = gs_app_permissions_new ();

	gs_app_permissions_set_flags (permissions,
				       GS_APP_PERMISSIONS_FLAGS_HOME_FULL |
				       GS_APP_PERMISSIONS_FLAGS_NETWORK |
				       GS_APP_PERMISSIONS_FLAGS_X11 |
				       GS_APP_PERMISSIONS_FLAGS_ESCAPE_SANDBOX);
	gs_app_permissions_seal (permissions);

	return permissions;
}

/* io.distrobox.app.content-rating-age (CLAUDE.md §4.3) is a single plain CSM
 * (Common Sense Media) minimum age, e.g. "0" for no objectionable content at
 * all — not a per-attribute OARS breakdown. Every oars-1.1 attribute id is
 * derived from that one age via as_content_rating_attribute_from_csm_age(),
 * the same mapping table AppStream itself uses to compute a minimum age from
 * explicit attributes, just run in reverse. Deliberate simplification for
 * this POC: a real metainfo.xml sets each attribute by hand, but that would
 * mean dozens of extra OCI labels for little practical gain here. Returns
 * NULL if @age_str is unset — gs_app_set_from_oci() then leaves the app's
 * content rating unset, same as today. */
static AsContentRating *
build_content_rating (const gchar *age_str)
{
	guint64 age;
	g_autoptr(AsContentRating) content_rating = NULL;
	g_autofree const gchar **ids = NULL;

	if (age_str == NULL || *age_str == '\0')
		return NULL;
	age = g_ascii_strtoull (age_str, NULL, 10);

	content_rating = as_content_rating_new ();
	as_content_rating_set_kind (content_rating, "oars-1.1");

	ids = as_content_rating_get_all_rating_ids ();
	for (guint i = 0; ids[i] != NULL; i++) {
		AsContentRatingValue value = as_content_rating_attribute_from_csm_age (ids[i], (guint) age);
		if (value != AS_CONTENT_RATING_VALUE_UNKNOWN)
			as_content_rating_add_attribute (content_rating, ids[i], value);
	}

	return g_steal_pointer (&content_rating);
}

static void
gs_app_set_from_oci (GsPlugin *plugin, GsApp *app, GsDistroboxOciApp *oci_app, const gchar *registry_url)
{
	g_autofree gchar *image_ref = gs_distrobox_oci_app_get_image_ref (oci_app, registry_url);
	g_autofree gchar *exported_desktop = find_exported_desktop_path (oci_app->id);
	g_autofree gchar *origin_id = registry_app_id_for_url (registry_url);
	g_autoptr(GsAppPermissions) permissions = build_unsandboxed_permissions ();
	gboolean installed = (exported_desktop != NULL);
	g_autofree gchar *installed_image_ref = NULL;
	g_autofree gchar *installed_version = NULL;
	/* has_update: the marker left by the install/update that produced the
	 * currently exported .desktop references a different image ref than the
	 * one the registry elects today (tasks/12-update-apps-flow.md) — i.e.
	 * the registry has since gained a newer tag than what is provisioned. */
	gboolean has_update = installed &&
		read_installed_ref_marker (oci_app->id, &installed_image_ref, &installed_version) &&
		g_strcmp0 (installed_image_ref, image_ref) != 0;

	gs_app_set_management_plugin (app, plugin);
	gs_app_set_kind (app, AS_COMPONENT_KIND_DESKTOP_APP);
	gs_app_set_scope (app, AS_COMPONENT_SCOPE_USER);

	if (oci_app->name != NULL)
		gs_app_set_name (app, GS_APP_QUALITY_NORMAL, oci_app->name);
	if (oci_app->summary != NULL)
		gs_app_set_summary (app, GS_APP_QUALITY_NORMAL, oci_app->summary);
	if (oci_app->description != NULL)
		gs_app_set_description (app, GS_APP_QUALITY_NORMAL, oci_app->description);
	/* has_update: show the version actually installed as the current one,
	 * and the registry's newer tag as the pending update — otherwise (no
	 * update, or a not-yet-installed app) just the registry's version, as
	 * before. gs_app_set_update_version(NULL) clears any update-version left
	 * over from a previous refine once an update has been applied. */
	if (has_update && installed_version != NULL) {
		gs_app_set_version (app, installed_version);
		gs_app_set_update_version (app, oci_app->version);
	} else {
		if (oci_app->version != NULL)
			gs_app_set_version (app, oci_app->version);
		gs_app_set_update_version (app, NULL);
	}
	if (oci_app->license != NULL)
		gs_app_set_license (app, GS_APP_QUALITY_NORMAL, oci_app->license);
	if (oci_app->category != NULL)
		gs_app_add_category (app, oci_app->category);
	add_app_screenshots (app, oci_app->screenshots);

	/* Fields below mirror what a classic Flatpak metainfo.xml carries and
	 * gs-details-page.c actually renders — developer byline, the six
	 * AsUrlKind link rows, the OARS age rating, and the release
	 * date/notes used for version history and update dialogs. All
	 * optional (CLAUDE.md §4.3): an image without these labels behaves
	 * exactly as before. */
	if (oci_app->developer != NULL)
		gs_app_set_developer_name (app, oci_app->developer);
	if (oci_app->url_homepage != NULL)
		gs_app_set_url (app, AS_URL_KIND_HOMEPAGE, oci_app->url_homepage);
	if (oci_app->url_bugtracker != NULL)
		gs_app_set_url (app, AS_URL_KIND_BUGTRACKER, oci_app->url_bugtracker);
	if (oci_app->url_donation != NULL)
		gs_app_set_url (app, AS_URL_KIND_DONATION, oci_app->url_donation);
	if (oci_app->url_translate != NULL)
		gs_app_set_url (app, AS_URL_KIND_TRANSLATE, oci_app->url_translate);
	if (oci_app->url_help != NULL)
		gs_app_set_url (app, AS_URL_KIND_HELP, oci_app->url_help);
	if (oci_app->url_contact != NULL)
		gs_app_set_url (app, AS_URL_KIND_CONTACT, oci_app->url_contact);
	if (oci_app->content_rating_age != NULL) {
		g_autoptr(AsContentRating) content_rating = build_content_rating (oci_app->content_rating_age);
		if (content_rating != NULL)
			gs_app_set_content_rating (app, content_rating);
	}
	if (oci_app->release_date != NULL) {
		g_autoptr(GDateTime) release_date = g_date_time_new_from_iso8601 (oci_app->release_date, NULL);
		if (release_date != NULL)
			gs_app_set_release_date (app, (guint64) g_date_time_to_unix (release_date));
	}
	if (oci_app->release_notes != NULL)
		gs_app_set_update_details_text (app, oci_app->release_notes);
	add_app_version_history (app, oci_app->releases);

	gs_app_set_origin (app, origin_id);
	gs_app_set_origin_hostname (app, registry_url);

	gs_app_set_metadata (app, METADATA_IMAGE_REF, image_ref);
	gs_app_set_metadata (app, METADATA_CONTAINER, oci_app->id);
	gs_app_set_metadata (app, METADATA_EXEC, oci_app->exec);
	gs_app_set_metadata (app, METADATA_ICON, oci_app->icon);
	gs_app_set_metadata (app, METADATA_ICON_DATA, oci_app->icon_data);

	if (has_update)
		gs_app_set_state (app, GS_APP_STATE_UPDATABLE_LIVE);
	else
		gs_app_set_state (app, installed ? GS_APP_STATE_INSTALLED : GS_APP_STATE_AVAILABLE);
	gs_app_set_permissions (app, permissions);

	update_app_icon (app);
}

/* --- list_apps --- */

static void
list_apps_thread_cb (GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable)
{
	GsPluginDistroboxOci *self = GS_PLUGIN_DISTROBOX_OCI (source_object);
	GsPluginListAppsData *data = task_data;
	g_autoptr(GPtrArray) explicit_registry_urls = NULL;
	g_autoptr(GPtrArray) registry_urls = gs_distrobox_oci_podman_list_registries (&explicit_registry_urls);
	g_autoptr(GsAppList) list = gs_app_list_new ();
	const gchar * const *keywords = data->query != NULL ? gs_app_query_get_keywords (data->query) : NULL;
	GsAppQueryTristate is_installed = data->query != NULL ?
		gs_app_query_get_is_installed (data->query) : GS_APP_QUERY_TRISTATE_UNSET;
	const AsComponentKind *component_kinds = data->query != NULL ?
		gs_app_query_get_component_kinds (data->query) : NULL;
	/* Only fetched to be able to reject any query which sets them — this
	 * plugin doesn’t implement any of them (tasks/09). */
	GDateTime *released_since = data->query != NULL ? gs_app_query_get_released_since (data->query) : NULL;
	GsAppQueryTristate is_curated = data->query != NULL ?
		gs_app_query_get_is_curated (data->query) : GS_APP_QUERY_TRISTATE_UNSET;
	GsAppQueryTristate is_featured = data->query != NULL ?
		gs_app_query_get_is_featured (data->query) : GS_APP_QUERY_TRISTATE_UNSET;
	GsCategory *category = data->query != NULL ? gs_app_query_get_category (data->query) : NULL;
	const gchar * const *developers = data->query != NULL ? gs_app_query_get_developers (data->query) : NULL;
	GsApp *alternate_of = data->query != NULL ? gs_app_query_get_alternate_of (data->query) : NULL;
	const gchar *provides_tag = NULL;
	GsAppQueryTristate is_for_update = data->query != NULL ?
		gs_app_query_get_is_for_update (data->query) : GS_APP_QUERY_TRISTATE_UNSET;

	if (data->query != NULL)
		gs_app_query_get_provides (data->query, &provides_tag);

	/* This plugin supports five shapes of query: a keyword search, a request
	 * for installed apps (is_installed=TRUE only — this plugin has no notion
	 * of "explicitly not installed" beyond "not requested", so FALSE is
	 * rejected same as everything else below), a request for apps with a
	 * pending update (is_for_update=TRUE only, same asymmetry — see
	 * has_update in gs_app_set_from_oci, tasks/12-update-apps-flow.md), a
	 * category lookup (category=<GsCategory>, matched against the single flat
	 * io.distrobox.app.category label via gs_category_has_desktop_group()
	 * further down — no sub-category granularity, see tasks/15 and
	 * CLAUDE.md §4.3), and the "Software Repositories" dialog's
	 * component-kinds=REPOSITORY lookup (handled further down). Every other
	 * property (curated, featured, developers, provides, released_since,
	 * alternate_of) is unimplemented and rejected outright regardless of its
	 * value, and combining more than one property at once is rejected too —
	 * same guard shape as every other source plugin (dummy, flatpak, snap,
	 * packagekit…), see tasks/09-list-apps-query-filtering.md. */
	if ((released_since == NULL &&
	     is_curated == GS_APP_QUERY_TRISTATE_UNSET &&
	     is_featured == GS_APP_QUERY_TRISTATE_UNSET &&
	     category == NULL &&
	     is_installed == GS_APP_QUERY_TRISTATE_UNSET &&
	     developers == NULL &&
	     keywords == NULL &&
	     alternate_of == NULL &&
	     provides_tag == NULL &&
	     is_for_update == GS_APP_QUERY_TRISTATE_UNSET &&
	     component_kinds == NULL) ||
	    is_installed == GS_APP_QUERY_TRISTATE_FALSE ||
	    is_for_update == GS_APP_QUERY_TRISTATE_FALSE ||
	    released_since != NULL ||
	    is_curated != GS_APP_QUERY_TRISTATE_UNSET ||
	    is_featured != GS_APP_QUERY_TRISTATE_UNSET ||
	    developers != NULL ||
	    alternate_of != NULL ||
	    provides_tag != NULL ||
	    (component_kinds != NULL && !gs_component_kind_array_contains (component_kinds, AS_COMPONENT_KIND_REPOSITORY)) ||
	    gs_app_query_get_n_properties_set (data->query) != 1) {
		g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
					 "Unsupported query");
		return;
	}

	/* No registry known to podman on this host (see
	 * gs_distrobox_oci_podman_list_registries): mirrors flatpak with zero
	 * remotes set up — nothing to show in the store and no repository entry
	 * either. Checked first, before even the repository-kind short-circuit
	 * below, since there is no repository to represent at all in this state. */
	if (registry_urls->len == 0) {
		g_task_return_pointer (task, g_steal_pointer (&list), g_object_unref);
		return;
	}

	/* "Software Repositories" dialog query (component-kinds=REPOSITORY only,
	 * see gs-repos-dialog.c:reload_sources()): return one repository GsApp
	 * per discovered registry and nothing else — no need to contact any
	 * registry at all for this (tasks/07). Same short-circuit pattern as
	 * plugins/flatpak/gs-plugin-flatpak.c's list_apps_thread_cb for a
	 * component-kinds-only query. */
	if (component_kinds != NULL && gs_component_kind_array_contains (component_kinds, AS_COMPONENT_KIND_REPOSITORY)) {
		for (guint i = 0; i < registry_urls->len; i++) {
			g_autoptr(GsApp) repository_app = create_repository_app (self, g_ptr_array_index (registry_urls, i));
			gs_app_list_add (list, repository_app);
		}
		g_task_return_pointer (task, g_steal_pointer (&list), g_object_unref);
		return;
	}

	for (guint r = 0; r < registry_urls->len; r++) {
		const gchar *registry_url = g_ptr_array_index (registry_urls, r);
		g_autoptr(GsDistroboxOciRegistry) registry = NULL;
		g_autoptr(GPtrArray) oci_apps = NULL;
		g_autoptr(GError) local_error = NULL;

		/* Registry disabled from the "Software Repositories" dialog, or by
		 * policy (is_registry_url_enabled: disabled-registries denylist or
		 * enabled-registries allowlist, see disable_repository_thread_cb
		 * below): behave like a remote with no apps rather than contacting a
		 * registry the user asked us to stop using — mirrors Flatpak, where a
		 * disabled remote no longer offers anything for browsing/install
		 * (already exported/installed apps are untouched, since their
		 * .desktop lives on the host independently of the registry, see
		 * find_exported_desktop_path — they just won't show up in the store
		 * while disabled). */
		if (!is_registry_url_enabled (self, registry_url))
			continue;

		registry = gs_distrobox_oci_registry_new (self->soup_session, registry_url);
		oci_apps = gs_distrobox_oci_registry_list_apps (registry, cancellable, &local_error);
		if (oci_apps == NULL) {
			/* One unreachable/unfriendly registry (e.g. a public
			 * unqualified-search-registries entry that rejects anonymous
			 * catalog listing) must not take down the whole store — skip it
			 * and keep going with the others, same tolerance as
			 * gs_distrobox_oci_registry_list_apps() already has per-repo. */
			g_message ("distrobox-oci: skipping registry '%s': %s", registry_url,
			           local_error != NULL ? local_error->message : "unknown error");

			/* Only surface a visible event for explicitly-configured
			 * [[registry]] entries (e.g. the local dev registry, or one an
			 * admin added on purpose): those failing is abnormal and worth
			 * a toast. unqualified-search-registries public hosts (docker.io
			 * and friends) almost always reject anonymous /v2/_catalog
			 * (CLAUDE.md §4.4) — an *expected* failure on every single
			 * refresh, which would just spam the user — so those stay
			 * log-only, same as before this task (tasks/13). WARNING
			 * (not INTERACTIVE): a toast, not a dialog interrupting the
			 * user, since other registries may still have produced apps. */
			if (data->event_callback != NULL && local_error != NULL &&
			    g_ptr_array_find_with_equal_func (explicit_registry_urls, registry_url,
			                                       g_str_equal, NULL)) {
				g_autoptr(GError) event_error = NULL;
				g_autoptr(GsPluginEvent) event = NULL;

				g_set_error (&event_error, local_error->domain, local_error->code,
				             "Registry '%s' unavailable: %s", registry_url,
				             local_error->message);
				event = gs_plugin_event_new ("error", event_error, NULL);
				gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_WARNING);
				data->event_callback (GS_PLUGIN (self), event, data->event_user_data);
			}

			continue;
		}

		for (guint i = 0; i < oci_apps->len; i++) {
			GsDistroboxOciApp *oci_app = g_ptr_array_index (oci_apps, i);
			/* Reuse the same GsApp instance across calls (per-plugin cache,
			 * keyed by our own app id rather than the unique-id default —
			 * simpler, and available before gs_app_set_from_oci() has set
			 * scope/kind). Without this, every page that triggers its own
			 * list_apps() (overview, category, search…) gets a distinct
			 * object for the same app, so install/uninstall — which mutate
			 * whichever instance the UI handed them — never update the
			 * others: they stay on stale state/icon until that other page
			 * happens to re-query. Same pattern as gs_flatpak_create_app()
			 * in gs-flatpak.c. */
			g_autoptr(GsApp) app = gs_plugin_cache_lookup (GS_PLUGIN (self), oci_app->id);
			gboolean matches = TRUE;

			if (app == NULL) {
				app = gs_app_new (oci_app->id);
				gs_plugin_cache_add (GS_PLUGIN (self), oci_app->id, app);
			}

			gs_app_set_from_oci (GS_PLUGIN (self), app, oci_app, registry_url);

			if (keywords != NULL) {
				matches = FALSE;
				for (gsize k = 0; keywords[k] != NULL && !matches; k++) {
					if ((oci_app->name != NULL && g_strstr_len (oci_app->name, -1, keywords[k]) != NULL) ||
					    (oci_app->summary != NULL && g_strstr_len (oci_app->summary, -1, keywords[k]) != NULL))
						matches = TRUE;
				}
			}
			/* gs_app_is_installed() also covers GS_APP_STATE_UPDATABLE_LIVE
			 * (tasks/12-update-apps-flow.md): an app awaiting an update is
			 * still installed, just not on the latest tag — caught live by
			 * testing this query against a real app with a pending update,
			 * which an exact GS_APP_STATE_INSTALLED comparison wrongly
			 * excluded from the "installed" list. */
			if (matches && is_installed == GS_APP_QUERY_TRISTATE_TRUE)
				matches = gs_app_is_installed (app);
			if (matches && is_for_update == GS_APP_QUERY_TRISTATE_TRUE)
				matches = (gs_app_get_state (app) == GS_APP_STATE_UPDATABLE_LIVE);
			/* oci_app->category is a single flat desktop-group string (e.g.
			 * "Development"), not a list, so a direct membership test is
			 * enough — no need to iterate gs_category_get_desktop_groups()
			 * like plugins/core's gs_appstream_add_category_apps() does for
			 * a multi-valued AppStream <categories> list. Only matches the
			 * "all" sub-category of a top-level category tile (whose sole
			 * desktop group is the bare menu-spec string), never a more
			 * specific sub-category — see tasks/15-category-query-support.md
			 * and CLAUDE.md §4.3. */
			if (matches && category != NULL)
				matches = (oci_app->category != NULL &&
				           gs_category_has_desktop_group (category, oci_app->category));

			if (matches)
				gs_app_list_add (list, app);
		}
	}

	g_task_return_pointer (task, g_steal_pointer (&list), g_object_unref);
}

static void
gs_plugin_distrobox_oci_list_apps_async (GsPlugin              *plugin,
                                          GsAppQuery            *query,
                                          GsPluginListAppsFlags  flags,
                                          GsPluginEventCallback  event_callback,
                                          void                  *event_user_data,
                                          GCancellable          *cancellable,
                                          GAsyncReadyCallback    callback,
                                          gpointer               user_data)
{
	g_autoptr(GTask) task = NULL;

	task = gs_plugin_list_apps_data_new_task (plugin, query, flags, event_callback, event_user_data,
	                                          cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_distrobox_oci_list_apps_async);
	g_task_run_in_thread (task, list_apps_thread_cb);
}

static GsAppList *
gs_plugin_distrobox_oci_list_apps_finish (GsPlugin *plugin, GAsyncResult *result, GError **error)
{
	return g_task_propagate_pointer (G_TASK (result), error);
}

/* --- refresh_metadata ---
 *
 * The registry is queried live on every list_apps() (no persistent cache
 * for this POC), so there is nothing to refresh separately here. */

static void
gs_plugin_distrobox_oci_refresh_metadata_async (GsPlugin                     *plugin,
                                                 guint64                       cache_age_secs,
                                                 GsPluginRefreshMetadataFlags  flags,
                                                 GsPluginEventCallback         event_callback,
                                                 void                         *event_user_data,
                                                 GCancellable                 *cancellable,
                                                 GAsyncReadyCallback           callback,
                                                 gpointer                      user_data)
{
	g_autoptr(GTask) task = g_task_new (plugin, cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_distrobox_oci_refresh_metadata_async);
	g_task_return_boolean (task, TRUE);
}

static gboolean
gs_plugin_distrobox_oci_refresh_metadata_finish (GsPlugin *plugin, GAsyncResult *result, GError **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

/* --- subprocess helper (distrobox create/enter/export/rm) ---
 *
 * @step_desc describes the current step (e.g. "creating the container") for
 * visible tracking without having to enable G_MESSAGES_DEBUG (g_message, not
 * g_debug: each of these steps takes several seconds — cf. the user report
 * of an install that seemed stuck for ~30s with no trace at all in the
 * GNOME Software logs, which only log its own state transitions, not what
 * plugins do in between).
 *
 * Flatpak sandboxing (CLAUDE.md §4.6, tasks/06-flatpak-sandboxing-decision.md):
 * unlike the other source plugins (PackageKit/rpm-ostree over D-Bus, Flatpak
 * via libflatpak linked directly), this plugin's only way to drive
 * distrobox is shelling out to host binaries — invisible from inside a
 * Flatpak sandbox. When gs_running_sandboxed() detects one (presence of
 * /.flatpak-info, the standard flatpak-provided marker), argv is routed
 * through `flatpak-spawn --host` so it runs on the host instead of inside
 * our own mount namespace. This requires whichever Flatpak wraps
 * gnome-software to hold --talk-name=org.freedesktop.Flatpak — outside this
 * repo's control; if missing, flatpak-spawn itself fails and its stderr is
 * surfaced through the same error path as any other failed step below. */

static gboolean
gs_running_sandboxed (void)
{
	return g_file_test ("/.flatpak-info", G_FILE_TEST_EXISTS);
}

static gboolean
run_argv (const gchar *step_desc, const gchar * const *argv, GCancellable *cancellable, GError **error)
{
	g_autoptr(GSubprocess) subprocess = NULL;
	g_autofree gchar *stdout_buf = NULL;
	g_autofree gchar *stderr_buf = NULL;
	g_autoptr(GPtrArray) host_argv = NULL;
	const gchar * const *real_argv = argv;
	gint64 start_us = g_get_monotonic_time ();

	g_message ("distrobox-oci: %s…", step_desc);

	if (gs_running_sandboxed ()) {
		host_argv = g_ptr_array_new ();
		g_ptr_array_add (host_argv, (gpointer) "flatpak-spawn");
		g_ptr_array_add (host_argv, (gpointer) "--host");
		for (guint i = 0; argv[i] != NULL; i++)
			g_ptr_array_add (host_argv, (gpointer) argv[i]);
		g_ptr_array_add (host_argv, NULL);
		real_argv = (const gchar * const *) host_argv->pdata;
	}

	subprocess = g_subprocess_newv (real_argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, error);
	if (subprocess == NULL)
		return FALSE;

	if (!g_subprocess_communicate_utf8 (subprocess, NULL, cancellable, &stdout_buf, &stderr_buf, error))
		return FALSE;

	if (!g_subprocess_get_successful (subprocess)) {
		g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "'%s' failed: %s",
		            argv[0], (stderr_buf != NULL && *stderr_buf != '\0') ? stderr_buf : "unknown error");
		return FALSE;
	}

	g_message ("distrobox-oci: %s — done in %.1fs", step_desc,
	           (g_get_monotonic_time () - start_us) / 1000000.0);
	return TRUE;
}

/* progress_callback must only be called in the GMainContext of the GTask
 * carried by progress_user_data on the caller's side (see
 * gs-plugin-job-{install,uninstall}-apps.c:plugin_progress_cb, which does
 * `g_assert (g_main_context_is_owner (g_task_get_context (task)))`) —
 * install_one_app/uninstall_one_app run in the g_task_run_in_thread worker
 * thread, so a direct call would trip that assertion. We go through
 * g_main_context_invoke_full on the context of *our* GTask (retrieved via
 * g_task_get_context() in install_apps_thread_cb, readable from any thread
 * — this is the same mechanism GTask uses internally for its own
 * completion callbacks). */

typedef struct {
	GsPlugin                  *plugin;
	GsPluginProgressCallback   progress_callback;
	gpointer                   progress_user_data;
	guint                      percentage;
} ProgressInvokeData;

static gboolean
progress_invoke_cb (gpointer user_data)
{
	ProgressInvokeData *data = user_data;
	data->progress_callback (data->plugin, data->percentage, data->progress_user_data);
	return G_SOURCE_REMOVE;
}

static void
report_progress (GMainContext *context, GsPlugin *plugin,
                  GsPluginProgressCallback progress_callback, gpointer progress_user_data,
                  guint percentage)
{
	ProgressInvokeData *data;

	if (progress_callback == NULL)
		return;

	data = g_new0 (ProgressInvokeData, 1);
	data->plugin = plugin;
	data->progress_callback = progress_callback;
	data->progress_user_data = progress_user_data;
	data->percentage = percentage;

	g_main_context_invoke_full (context, G_PRIORITY_DEFAULT, progress_invoke_cb, data, g_free);
}

/* --- install_apps ---
 *
 * Sequence validated in practice on lm-studio_distrobox, see CLAUDE.md §4.5:
 *   distrobox create --yes --image <ref> --name <container>
 *   distrobox enter <container> -- true                    (provisions)
 *   distrobox enter <container> -- distrobox-export --app <exec> --export-label none
 *
 * 3 blocking steps (each can take several seconds, especially the first
 * `enter` which provisions the container): progress is reported via
 * progress_callback after each one, on the overall scale of the list of
 * apps to install (@step_done/@step_total, shared between apps by
 * install_apps_thread_cb).
 *
 * Rollback: if `enter -- true` or `distrobox-export` fails once `distrobox
 * create` has already succeeded, the container is always safe to remove —
 * METADATA_CONTAINER is derived 1:1 from the app id (line ~263), so it is
 * always a container dedicated to this single app, created on the fly by
 * this very call, never a pre-existing/shared one (CLAUDE.md §4.5). Without
 * this, a failure on those later steps left an orphaned container on the
 * host, invisible to the user (`distrobox list`), with no app associated to
 * it (see tasks/05-install-rollback-on-failure.md).
 */

/* The version to record in the installed-ref marker (tasks/12) once
 * image_ref is provisioned: gs_app_get_update_version() if this install is
 * actually applying a pending update (see has_update in
 * gs_app_set_from_oci — @app still carries the *old* installed version in
 * gs_app_get_version() at that point, and the *new* one as its update
 * version), otherwise plain gs_app_get_version() for a first-time install. */
static const gchar *
version_being_installed (GsApp *app)
{
	const gchar *update_version = gs_app_get_update_version (app);
	return update_version != NULL ? update_version : gs_app_get_version (app);
}

static void
rollback_failed_install (const gchar *app_id, const gchar *container)
{
	const gchar *rm_argv[] = { "distrobox", "rm", "--force", container, NULL };
	g_autofree gchar *step_desc = g_strdup_printf ("'%s': rolling back container '%s' after failed install", app_id, container);
	g_autoptr(GError) rollback_error = NULL;

	/* Cleanup must run to completion even if the failure that triggered it
	 * was cancellation of the caller's cancellable — pass NULL rather than
	 * propagate it, otherwise this subprocess would be rejected immediately
	 * and the container would be left orphaned anyway. */
	if (!run_argv (step_desc, rm_argv, NULL, &rollback_error)) {
		g_warning ("distrobox-oci: rollback of container '%s' for '%s' failed, it may be left orphaned: %s",
		           container, app_id, rollback_error != NULL ? rollback_error->message : "unknown error");
	}
}

static gboolean
install_one_app (GMainContext *context, GsPlugin *plugin, GsApp *app,
                  GsPluginProgressCallback progress_callback, gpointer progress_user_data,
                  guint *step_done, guint step_total,
                  GCancellable *cancellable, GError **error)
{
	const gchar *app_id = gs_app_get_id (app);
	const gchar *image_ref = gs_app_get_metadata_item (app, METADATA_IMAGE_REF);
	const gchar *container = gs_app_get_metadata_item (app, METADATA_CONTAINER);
	const gchar *exec_desktop = gs_app_get_metadata_item (app, METADATA_EXEC);
	const gchar *create_argv[] = { "distrobox", "create", "--yes", "--image", image_ref, "--name", container, NULL };
	const gchar *enter_argv[] = { "distrobox", "enter", container, "--", "true", NULL };
	const gchar *export_argv[] = { "distrobox", "enter", container, "--",
	                               "distrobox-export", "--app", exec_desktop, "--export-label", "none", NULL };
	g_autofree gchar *step_create = NULL;
	g_autofree gchar *step_enter = NULL;
	g_autofree gchar *step_export = NULL;

	if (image_ref == NULL || container == NULL || exec_desktop == NULL) {
		g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
				     "distrobox-oci app without install metadata (list_apps not called?)");
		return FALSE;
	}

	gs_app_set_state (app, GS_APP_STATE_INSTALLING);
	g_message ("distrobox-oci: install of '%s' started (container '%s')", app_id, container);

	step_create = g_strdup_printf ("'%s': creating container '%s'", app_id, container);
	step_enter = g_strdup_printf ("'%s': provisioning container '%s'", app_id, container);
	step_export = g_strdup_printf ("'%s': exporting application", app_id);

	if (!run_argv (step_create, create_argv, cancellable, error)) {
		g_message ("distrobox-oci: failed for '%s': %s", app_id,
		           (error != NULL && *error != NULL) ? (*error)->message : "unknown error");
		gs_app_set_state_recover (app);
		return FALSE;
	}
	(*step_done)++;
	report_progress (context, plugin, progress_callback, progress_user_data, (*step_done) * 100 / step_total);

	if (!run_argv (step_enter, enter_argv, cancellable, error)) {
		g_message ("distrobox-oci: failed for '%s': %s", app_id,
		           (error != NULL && *error != NULL) ? (*error)->message : "unknown error");
		rollback_failed_install (app_id, container);
		gs_app_set_state_recover (app);
		return FALSE;
	}
	(*step_done)++;
	report_progress (context, plugin, progress_callback, progress_user_data, (*step_done) * 100 / step_total);

	if (!run_argv (step_export, export_argv, cancellable, error)) {
		g_message ("distrobox-oci: failed for '%s': %s", app_id,
		           (error != NULL && *error != NULL) ? (*error)->message : "unknown error");
		rollback_failed_install (app_id, container);
		gs_app_set_state_recover (app);
		return FALSE;
	}
	(*step_done)++;
	report_progress (context, plugin, progress_callback, progress_user_data, (*step_done) * 100 / step_total);

	{
		/* Read before clearing update_version below — see
		 * version_being_installed()'s doc comment. */
		g_autofree gchar *new_version = g_strdup (version_being_installed (app));

		gs_app_set_state (app, GS_APP_STATE_INSTALLED);
		write_installed_ref_marker (container, image_ref, new_version);
		if (new_version != NULL)
			gs_app_set_version (app, new_version);
		gs_app_set_update_version (app, NULL);
	}
	update_app_icon (app);
	g_message ("distrobox-oci: install of '%s' finished", app_id);
	return TRUE;
}

static void
install_apps_thread_cb (GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable)
{
	GsPlugin *plugin = GS_PLUGIN (source_object);
	GsPluginInstallAppsData *data = task_data;
	GMainContext *context = g_task_get_context (task);
	guint step_done = 0;
	guint step_total = gs_app_list_length (data->apps) * 3;
	g_autoptr(GError) local_error = NULL;

	for (guint i = 0; i < gs_app_list_length (data->apps); i++) {
		GsApp *app = gs_app_list_index (data->apps, i);
		if (!install_one_app (context, plugin, app, data->progress_callback, data->progress_user_data,
		                       &step_done, step_total, cancellable, &local_error)) {
			g_task_return_error (task, g_steal_pointer (&local_error));
			return;
		}
	}
	g_task_return_boolean (task, TRUE);
}

static void
gs_plugin_distrobox_oci_install_apps_async (GsPlugin                            *plugin,
                                             GsAppList                           *apps,
                                             GsPluginInstallAppsFlags             flags,
                                             GsPluginProgressCallback             progress_callback,
                                             gpointer                             progress_user_data,
                                             GsPluginEventCallback                event_callback,
                                             void                                *event_user_data,
                                             GsPluginAppNeedsUserActionCallback   app_needs_user_action_callback,
                                             gpointer                             app_needs_user_action_data,
                                             GCancellable                        *cancellable,
                                             GAsyncReadyCallback                  callback,
                                             gpointer                             user_data)
{
	g_autoptr(GTask) task = NULL;

	task = gs_plugin_install_apps_data_new_task (plugin, apps, flags, progress_callback, progress_user_data,
	                                             event_callback, event_user_data,
	                                             app_needs_user_action_callback, app_needs_user_action_data,
	                                             cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_distrobox_oci_install_apps_async);
	g_task_run_in_thread (task, install_apps_thread_cb);
}

static gboolean
gs_plugin_distrobox_oci_install_apps_finish (GsPlugin *plugin, GAsyncResult *result, GError **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

/* --- uninstall_apps ---
 *
 *   distrobox enter <container> -- distrobox-export --app <exec> --delete
 *   distrobox rm --force <container>
 *
 * 2 steps counted for progress (@step_done/@step_total), even if the
 * unexport is skipped for lack of METADATA_EXEC — we still advance the
 * counter to stay consistent with step_total computed upfront.
 */

static gboolean
uninstall_one_app (GMainContext *context, GsPlugin *plugin, GsApp *app,
                    GsPluginProgressCallback progress_callback, gpointer progress_user_data,
                    guint *step_done, guint step_total,
                    GCancellable *cancellable, GError **error)
{
	const gchar *app_id = gs_app_get_id (app);
	const gchar *container = gs_app_get_metadata_item (app, METADATA_CONTAINER);
	const gchar *exec_desktop = gs_app_get_metadata_item (app, METADATA_EXEC);
	const gchar *unexport_argv[] = { "distrobox", "enter", container, "--",
	                                 "distrobox-export", "--app", exec_desktop, "--delete", NULL };
	const gchar *rm_argv[] = { "distrobox", "rm", "--force", container, NULL };
	g_autofree gchar *step_unexport = NULL;
	g_autofree gchar *step_rm = NULL;

	if (container == NULL) {
		g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
				     "distrobox-oci app without an associated container");
		return FALSE;
	}

	gs_app_set_state (app, GS_APP_STATE_REMOVING);
	g_message ("distrobox-oci: uninstall of '%s' started (container '%s')", app_id, container);

	step_unexport = g_strdup_printf ("'%s': removing export", app_id);
	step_rm = g_strdup_printf ("'%s': removing container '%s'", app_id, container);

	if (exec_desktop != NULL && !run_argv (step_unexport, unexport_argv, cancellable, error)) {
		g_message ("distrobox-oci: failed for '%s': %s", app_id,
		           (error != NULL && *error != NULL) ? (*error)->message : "unknown error");
		gs_app_set_state_recover (app);
		return FALSE;
	}
	(*step_done)++;
	report_progress (context, plugin, progress_callback, progress_user_data, (*step_done) * 100 / step_total);

	if (!run_argv (step_rm, rm_argv, cancellable, error)) {
		g_message ("distrobox-oci: failed for '%s': %s", app_id,
		           (error != NULL && *error != NULL) ? (*error)->message : "unknown error");
		gs_app_set_state_recover (app);
		return FALSE;
	}
	(*step_done)++;
	report_progress (context, plugin, progress_callback, progress_user_data, (*step_done) * 100 / step_total);

	gs_app_set_state (app, GS_APP_STATE_AVAILABLE);
	gs_app_set_update_version (app, NULL);
	update_app_icon (app);
	remove_installed_ref_marker (container);
	g_message ("distrobox-oci: uninstall of '%s' finished", app_id);
	return TRUE;
}

static void
uninstall_apps_thread_cb (GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable)
{
	GsPlugin *plugin = GS_PLUGIN (source_object);
	GsPluginUninstallAppsData *data = task_data;
	GMainContext *context = g_task_get_context (task);
	guint step_done = 0;
	guint step_total = gs_app_list_length (data->apps) * 2;
	g_autoptr(GError) local_error = NULL;

	for (guint i = 0; i < gs_app_list_length (data->apps); i++) {
		GsApp *app = gs_app_list_index (data->apps, i);
		if (!uninstall_one_app (context, plugin, app, data->progress_callback, data->progress_user_data,
		                         &step_done, step_total, cancellable, &local_error)) {
			g_task_return_error (task, g_steal_pointer (&local_error));
			return;
		}
	}
	g_task_return_boolean (task, TRUE);
}

static void
gs_plugin_distrobox_oci_uninstall_apps_async (GsPlugin                            *plugin,
                                               GsAppList                           *apps,
                                               GsPluginUninstallAppsFlags           flags,
                                               GsPluginProgressCallback             progress_callback,
                                               gpointer                             progress_user_data,
                                               GsPluginEventCallback                event_callback,
                                               void                                *event_user_data,
                                               GsPluginAppNeedsUserActionCallback   app_needs_user_action_callback,
                                               gpointer                             app_needs_user_action_data,
                                               GCancellable                        *cancellable,
                                               GAsyncReadyCallback                  callback,
                                               gpointer                             user_data)
{
	g_autoptr(GTask) task = NULL;

	task = gs_plugin_uninstall_apps_data_new_task (plugin, apps, flags, progress_callback, progress_user_data,
	                                               event_callback, event_user_data,
	                                               app_needs_user_action_callback, app_needs_user_action_data,
	                                               cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_distrobox_oci_uninstall_apps_async);
	g_task_run_in_thread (task, uninstall_apps_thread_cb);
}

static gboolean
gs_plugin_distrobox_oci_uninstall_apps_finish (GsPlugin *plugin, GAsyncResult *result, GError **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

/* --- update_apps (tasks/12-update-apps-flow.md) ---
 *
 * "Updating" a distrobox-oci app means recreating its container against the
 * newer image ref the registry elects today (see has_update in
 * gs_app_set_from_oci): `distrobox create` does not pull a new image into an
 * already-existing container of the same name, so there is nothing to update
 * in place. Instead the outdated container is removed, then the exact same
 * create/enter/export sequence as a fresh install runs again
 * (install_one_app, reused as-is) against METADATA_IMAGE_REF — already
 * refreshed to the registry's current tag by the last list_apps(). The
 * exported .desktop is overwritten in place: the container name is unchanged
 * (still 1:1 derived from the app id, CLAUDE.md §4.5), so nothing on the
 * host-side needs to move.
 *
 * 4 steps counted for progress (@step_done/@step_total): the removal here,
 * plus install_one_app's own 3 (create/enter/export).
 */

static gboolean
update_one_app (GMainContext *context, GsPlugin *plugin, GsApp *app,
                 GsPluginProgressCallback progress_callback, gpointer progress_user_data,
                 guint *step_done, guint step_total,
                 GCancellable *cancellable, GError **error)
{
	const gchar *app_id = gs_app_get_id (app);
	const gchar *container = gs_app_get_metadata_item (app, METADATA_CONTAINER);
	const gchar *rm_argv[] = { "distrobox", "rm", "--force", container, NULL };
	g_autofree gchar *step_rm = NULL;

	if (container == NULL) {
		g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
				     "distrobox-oci app without an associated container");
		return FALSE;
	}

	gs_app_set_state (app, GS_APP_STATE_INSTALLING);
	g_message ("distrobox-oci: update of '%s' started (container '%s')", app_id, container);

	step_rm = g_strdup_printf ("'%s': removing outdated container '%s'", app_id, container);
	if (!run_argv (step_rm, rm_argv, cancellable, error)) {
		g_message ("distrobox-oci: failed for '%s': %s", app_id,
		           (error != NULL && *error != NULL) ? (*error)->message : "unknown error");
		gs_app_set_state_recover (app);
		return FALSE;
	}
	(*step_done)++;
	report_progress (context, plugin, progress_callback, progress_user_data, (*step_done) * 100 / step_total);

	return install_one_app (context, plugin, app, progress_callback, progress_user_data,
	                         step_done, step_total, cancellable, error);
}

static void
update_apps_thread_cb (GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable)
{
	GsPlugin *plugin = GS_PLUGIN (source_object);
	GsPluginUpdateAppsData *data = task_data;
	GMainContext *context = g_task_get_context (task);
	guint step_done = 0;
	guint step_total = gs_app_list_length (data->apps) * 4;
	g_autoptr(GError) local_error = NULL;

	for (guint i = 0; i < gs_app_list_length (data->apps); i++) {
		GsApp *app = gs_app_list_index (data->apps, i);
		if (!update_one_app (context, plugin, app, data->progress_callback, data->progress_user_data,
		                      &step_done, step_total, cancellable, &local_error)) {
			g_task_return_error (task, g_steal_pointer (&local_error));
			return;
		}
	}
	g_task_return_boolean (task, TRUE);
}

static void
gs_plugin_distrobox_oci_update_apps_async (GsPlugin                            *plugin,
                                            GsAppList                           *apps,
                                            GsPluginUpdateAppsFlags              flags,
                                            GsPluginProgressCallback             progress_callback,
                                            gpointer                             progress_user_data,
                                            GsPluginEventCallback                event_callback,
                                            void                                *event_user_data,
                                            GsPluginAppNeedsUserActionCallback   app_needs_user_action_callback,
                                            gpointer                             app_needs_user_action_data,
                                            GCancellable                        *cancellable,
                                            GAsyncReadyCallback                  callback,
                                            gpointer                             user_data)
{
	g_autoptr(GTask) task = NULL;

	task = gs_plugin_update_apps_data_new_task (plugin, apps, flags, progress_callback, progress_user_data,
	                                            event_callback, event_user_data,
	                                            app_needs_user_action_callback, app_needs_user_action_data,
	                                            cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_distrobox_oci_update_apps_async);

	/* Same as plugins/snap/gs-plugin-snap.c: no support for downloading an
	 * update ahead of applying it — `distrobox create` does both at once,
	 * there is no separate "fetch" step to run here. */
	if (flags & GS_PLUGIN_UPDATE_APPS_FLAGS_NO_APPLY) {
		g_task_return_boolean (task, TRUE);
		return;
	}

	g_task_run_in_thread (task, update_apps_thread_cb);
}

static gboolean
gs_plugin_distrobox_oci_update_apps_finish (GsPlugin *plugin, GAsyncResult *result, GError **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

/* --- launch ---
 *
 * The exported app already has a working .desktop on the host, whose Exec=
 * wraps `distrobox-enter -n <container> -- ...` (generated by
 * distrobox-export, see CLAUDE.md §4.5): we launch it directly via
 * GDesktopAppInfo rather than reconstructing the command ourselves. */

static void
launch_thread_cb (GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable)
{
	GsPluginLaunchData *data = task_data;
	const gchar *container = gs_app_get_metadata_item (data->app, METADATA_CONTAINER);
	g_autofree gchar *desktop_path = NULL;
	g_autoptr(GDesktopAppInfo) app_info = NULL;
	g_autoptr(GError) local_error = NULL;

	if (container == NULL) {
		g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED,
					 "distrobox-oci app without an associated container");
		return;
	}

	desktop_path = find_exported_desktop_path (container);
	if (desktop_path == NULL) {
		g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
					 "No .desktop exported for '%s' — is the app installed?", container);
		return;
	}

	app_info = g_desktop_app_info_new_from_filename (desktop_path);
	if (app_info == NULL) {
		g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED,
					 "'%s' is not a valid .desktop file", desktop_path);
		return;
	}

	if (!g_app_info_launch (G_APP_INFO (app_info), NULL, NULL, &local_error)) {
		g_task_return_error (task, g_steal_pointer (&local_error));
		return;
	}

	g_task_return_boolean (task, TRUE);
}

static void
gs_plugin_distrobox_oci_launch_async (GsPlugin             *plugin,
                                       GsApp                *app,
                                       GsPluginLaunchFlags   flags,
                                       GCancellable         *cancellable,
                                       GAsyncReadyCallback   callback,
                                       gpointer              user_data)
{
	g_autoptr(GTask) task = NULL;

	task = gs_plugin_launch_data_new_task (plugin, app, flags, cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_distrobox_oci_launch_async);
	g_task_run_in_thread (task, launch_thread_cb);
}

static gboolean
gs_plugin_distrobox_oci_launch_finish (GsPlugin *plugin, GAsyncResult *result, GError **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

/* --- enable_repository / disable_repository ---
 *
 * (tasks/07-expose-registry-as-repository.md) Backend is
 * set_registry_url_enabled()/is_registry_url_enabled() — a disabled-registries
 * denylist or an enabled-registries allowlist depending on the
 * all-registries-disabled GSettings key (CLAUDE.md §4.4: registries
 * themselves are discovered from podman's own config, not stored by the
 * plugin — enabling/disabling only gates whether list_apps_thread_cb browses
 * a given one, see above). Which registry a given repository GsApp stands
 * for is read back from METADATA_REGISTRY_URL, set once in
 * create_repository_app(). Pattern (task data,
 * management-plugin/kind assertions) mirrors plugins/flatpak/gs-plugin-flatpak.c's
 * enable_repository_thread_cb/disable_repository_thread_cb, minus the
 * gs_worker_thread_queue indirection: this plugin has no dedicated worker
 * thread elsewhere either (install/uninstall/launch all just use
 * g_task_run_in_thread), so we don't introduce one solely for this.
 *
 * install_repository_async/remove_repository_async are deliberately left
 * unimplemented (task 07, point 4): registries are discovered from the host's
 * podman configuration, not added/removed through this plugin's UI —
 * "installing" or "removing" the repository has no meaningful action to
 * perform here (edit containers-registries.conf instead). A plugin leaving
 * these two vfuncs NULL is handled gracefully by
 * gs-plugin-job-manage-repository.c (the operation is just skipped for this
 * plugin, not treated as an error, as long as at least one other plugin —
 * or this one via enable/disable — handles the requested operation). */

static void
gs_plugin_distrobox_oci_enable_repository_async (GsPlugin                     *plugin,
                                                   GsApp                        *repository,
                                                   GsPluginManageRepositoryFlags flags,
                                                   GsPluginEventCallback         event_callback,
                                                   void                         *event_user_data,
                                                   GCancellable                 *cancellable,
                                                   GAsyncReadyCallback           callback,
                                                   gpointer                      user_data)
{
	GsPluginDistroboxOci *self = GS_PLUGIN_DISTROBOX_OCI (plugin);
	g_autoptr(GTask) task = NULL;
	const gchar *registry_url;

	task = gs_plugin_manage_repository_data_new_task (plugin, repository, flags, event_callback, event_user_data,
	                                                  cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_distrobox_oci_enable_repository_async);

	if (!gs_app_has_management_plugin (repository, plugin)) {
		g_task_return_boolean (task, TRUE);
		return;
	}
	g_assert (gs_app_get_kind (repository) == AS_COMPONENT_KIND_REPOSITORY);

	registry_url = gs_app_get_metadata_item (repository, METADATA_REGISTRY_URL);
	set_registry_url_enabled (self, registry_url, TRUE);
	gs_app_set_state (repository, GS_APP_STATE_INSTALLED);
	gs_plugin_repository_changed (plugin, repository);

	g_task_return_boolean (task, TRUE);
}

static gboolean
gs_plugin_distrobox_oci_enable_repository_finish (GsPlugin *plugin, GAsyncResult *result, GError **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

static void
gs_plugin_distrobox_oci_disable_repository_async (GsPlugin                     *plugin,
                                                    GsApp                        *repository,
                                                    GsPluginManageRepositoryFlags flags,
                                                    GsPluginEventCallback         event_callback,
                                                    void                         *event_user_data,
                                                    GCancellable                 *cancellable,
                                                    GAsyncReadyCallback           callback,
                                                    gpointer                      user_data)
{
	GsPluginDistroboxOci *self = GS_PLUGIN_DISTROBOX_OCI (plugin);
	g_autoptr(GTask) task = NULL;
	const gchar *registry_url;

	task = gs_plugin_manage_repository_data_new_task (plugin, repository, flags, event_callback, event_user_data,
	                                                  cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_distrobox_oci_disable_repository_async);

	if (!gs_app_has_management_plugin (repository, plugin)) {
		g_task_return_boolean (task, TRUE);
		return;
	}
	g_assert (gs_app_get_kind (repository) == AS_COMPONENT_KIND_REPOSITORY);

	registry_url = gs_app_get_metadata_item (repository, METADATA_REGISTRY_URL);
	set_registry_url_enabled (self, registry_url, FALSE);
	gs_app_set_state (repository, GS_APP_STATE_AVAILABLE);
	gs_plugin_repository_changed (plugin, repository);

	g_task_return_boolean (task, TRUE);
}

static gboolean
gs_plugin_distrobox_oci_disable_repository_finish (GsPlugin *plugin, GAsyncResult *result, GError **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

/* --- class_init --- */

static void
gs_plugin_distrobox_oci_class_init (GsPluginDistroboxOciClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GsPluginClass *plugin_class = GS_PLUGIN_CLASS (klass);

	object_class->dispose = gs_plugin_distrobox_oci_dispose;

	plugin_class->setup_async = gs_plugin_distrobox_oci_setup_async;
	plugin_class->setup_finish = gs_plugin_distrobox_oci_setup_finish;
	plugin_class->list_apps_async = gs_plugin_distrobox_oci_list_apps_async;
	plugin_class->list_apps_finish = gs_plugin_distrobox_oci_list_apps_finish;
	plugin_class->refresh_metadata_async = gs_plugin_distrobox_oci_refresh_metadata_async;
	plugin_class->refresh_metadata_finish = gs_plugin_distrobox_oci_refresh_metadata_finish;
	plugin_class->install_apps_async = gs_plugin_distrobox_oci_install_apps_async;
	plugin_class->install_apps_finish = gs_plugin_distrobox_oci_install_apps_finish;
	plugin_class->uninstall_apps_async = gs_plugin_distrobox_oci_uninstall_apps_async;
	plugin_class->uninstall_apps_finish = gs_plugin_distrobox_oci_uninstall_apps_finish;
	plugin_class->update_apps_async = gs_plugin_distrobox_oci_update_apps_async;
	plugin_class->update_apps_finish = gs_plugin_distrobox_oci_update_apps_finish;
	plugin_class->launch_async = gs_plugin_distrobox_oci_launch_async;
	plugin_class->launch_finish = gs_plugin_distrobox_oci_launch_finish;
	plugin_class->enable_repository_async = gs_plugin_distrobox_oci_enable_repository_async;
	plugin_class->enable_repository_finish = gs_plugin_distrobox_oci_enable_repository_finish;
	plugin_class->disable_repository_async = gs_plugin_distrobox_oci_disable_repository_async;
	plugin_class->disable_repository_finish = gs_plugin_distrobox_oci_disable_repository_finish;
}

GType
gs_plugin_query_type (void)
{
	return GS_TYPE_PLUGIN_DISTROBOX_OCI;
}
