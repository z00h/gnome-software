/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <gnome-software.h>

G_BEGIN_DECLS

#define GS_TYPE_PLUGIN_DISTROBOX_OCI (gs_plugin_distrobox_oci_get_type ())

G_DECLARE_FINAL_TYPE (GsPluginDistroboxOci, gs_plugin_distrobox_oci, GS, PLUGIN_DISTROBOX_OCI, GsPlugin)

G_END_DECLS
