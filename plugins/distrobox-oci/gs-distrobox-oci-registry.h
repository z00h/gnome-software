/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Minimal client for the Docker Registry HTTP V2 API (distribution-spec.oci.dev),
 * agnostic of the backend (Harbor, Pulp, Quay, Docker Registry...). Only uses
 * /v2/_catalog, /v2/<name>/tags/list, /v2/<name>/manifests/<ref> and
 * /v2/<name>/blobs/<digest> — never a proprietary API.
 *
 * All functions are synchronous and meant to be called from a GTask worker
 * thread (see gs_task_run_in_thread on the gs-plugin-distrobox-oci.c side),
 * never from the main thread.
 */

#pragma once

#include <glib.h>
#include <gio/gio.h>
#include <libsoup/soup.h>

G_BEGIN_DECLS

#define DISTROBOX_OCI_LABEL_PREFIX "io.distrobox.app."

/* Metadata for an OCI app, extracted from the io.distrobox.app.* labels of
 * the config blob (see CLAUDE.md §4.3). Never contains layer content. */
typedef struct {
	gchar *repo;    /* e.g. "lownergy/lm-studio" */
	gchar *tag;
	gchar *id;
	gchar *name;
	gchar *summary;
	gchar *description;
	gchar *icon;    /* absolute path *inside the image*, see gotcha §4.3 */
	gchar *icon_data; /* PNG ≤128×128 base64-encoded, see §4.3 — icon
	                    * displayable before install, without pulling layers */
	gchar *screenshots;
	gchar *category;
	gchar *version;
	gchar *license;
	gchar *exec;    /* absolute path of the .desktop to export via distrobox-export --app */
	/* Fields below mirror what a classic Flatpak <component>.metainfo.xml
	 * carries and gs-details-page.c actually renders, see CLAUDE.md §4.3.
	 * All optional: a NULL field simply leaves the corresponding GsApp
	 * property unset. */
	gchar *developer;         /* -> gs_app_set_developer_name(), the byline under the app title */
	gchar *url_homepage;      /* -> AS_URL_KIND_HOMEPAGE */
	gchar *url_bugtracker;    /* -> AS_URL_KIND_BUGTRACKER */
	gchar *url_donation;      /* -> AS_URL_KIND_DONATION */
	gchar *url_translate;     /* -> AS_URL_KIND_TRANSLATE */
	gchar *url_help;          /* -> AS_URL_KIND_HELP */
	gchar *url_contact;       /* -> AS_URL_KIND_CONTACT */
	gchar *content_rating_age; /* minimum OARS/CSM age as a plain integer string
	                             * (e.g. "0"), used to derive a full AsContentRating
	                             * — see gs_app_set_from_oci()/build_content_rating() */
	gchar *release_date;      /* ISO 8601 date (e.g. "2026-08-20"), -> gs_app_set_release_date() */
	gchar *release_notes;     /* plain text "what's new", -> gs_app_set_update_details_text() */
	gchar *releases;          /* full version history, -> gs_app_set_version_history(); format:
	                           * "version|date|notes" entries separated by ';', newest first
	                           * (see gs-plugin-distrobox-oci.c:add_app_version_history()) */
} GsDistroboxOciApp;

void gs_distrobox_oci_app_free (GsDistroboxOciApp *app);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsDistroboxOciApp, gs_distrobox_oci_app_free)

/* image_ref() returns "<host>/<repo>:<tag>", the reference to pass as-is
 * to `distrobox create --image`. */
gchar *gs_distrobox_oci_app_get_image_ref (GsDistroboxOciApp *app,
                                            const gchar       *registry_url);

typedef struct _GsDistroboxOciRegistry GsDistroboxOciRegistry;

GsDistroboxOciRegistry *gs_distrobox_oci_registry_new  (SoupSession *soup_session,
                                                         const gchar *registry_url);
void                    gs_distrobox_oci_registry_free (GsDistroboxOciRegistry *self);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsDistroboxOciRegistry, gs_distrobox_oci_registry_free)

/* Lists the registry's repos (/v2/_catalog). */
gchar **gs_distrobox_oci_registry_list_repositories (GsDistroboxOciRegistry  *self,
                                                      GCancellable            *cancellable,
                                                      GError                 **error);

/* Lists a repo's tags (/v2/<repo>/tags/list). */
gchar **gs_distrobox_oci_registry_list_tags (GsDistroboxOciRegistry  *self,
                                              const gchar             *repo,
                                              GCancellable            *cancellable,
                                              GError                 **error);

/* Fetches the io.distrobox.app.* labels of a repo:tag via the manifest +
 * the config blob only — never the layers (see CLAUDE.md §4.2). */
GsDistroboxOciApp *gs_distrobox_oci_registry_get_app_metadata (GsDistroboxOciRegistry  *self,
                                                                const gchar             *repo,
                                                                const gchar             *tag,
                                                                GCancellable            *cancellable,
                                                                GError                 **error);

/* Lists all apps discoverable on the registry (catalog + most recent tag
 * of each repo). Repos without an io.distrobox.app.id label are ignored
 * (they are not distrobox-oci apps). */
GPtrArray *gs_distrobox_oci_registry_list_apps (GsDistroboxOciRegistry  *self,
                                                 GCancellable            *cancellable,
                                                 GError                 **error);

G_END_DECLS
