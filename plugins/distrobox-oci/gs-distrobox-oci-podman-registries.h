/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Discovers the OCI registries already known to podman/buildah/skopeo on
 * this host, by reading containers-registries.conf(5) — instead of the
 * plugin requiring its own separate, manually-configured registry URL (see
 * CLAUDE.md §4.4). No dependency on podman itself (no subprocess, no
 * libpod/containers-image): the config format is simple enough to read
 * directly.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* Every registry configured for podman on this host, as base URLs with
 * scheme (e.g. "http://localhost:8080", "https://docker.io"), deduplicated
 * by host. Combines both the `[[registry]]` entries explicitly added by the
 * user/admin (e.g. a local test registry) and `unqualified-search-registries`
 * (the public registries used for short-name resolution, e.g. docker.io) —
 * see the parsing notes in the .c file for the simplifications made versus
 * the full TOML/containers-registries.conf spec. Never returns NULL; an
 * empty array means no config was found or nothing usable was in it, which
 * callers should treat like "no registry configured" (CLAUDE.md §4.4).
 *
 * @out_explicit_registry_urls: (optional) (out) (transfer full): if
 * non-%NULL, filled with a newly-allocated #GPtrArray of just the URLs that
 * came from an explicit `[[registry]]` table (a subset of the returned
 * array) — i.e. not from `unqualified-search-registries`. Used by
 * list_apps_thread_cb (tasks/13) to tell an abnormal failure (an
 * admin-configured registry gone unreachable) apart from an expected one (a
 * public search registry rejecting anonymous catalog listing, CLAUDE.md
 * §4.4), without a second parse of the config files. */
GPtrArray *gs_distrobox_oci_podman_list_registries (GPtrArray **out_explicit_registry_urls);

G_END_DECLS
