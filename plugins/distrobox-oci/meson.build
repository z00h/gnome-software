cargs = ['-DG_LOG_DOMAIN="GsPluginDistroboxOci"']

gs_plugin_distrobox_oci = shared_module(
  'gs_plugin_distrobox_oci',
  sources : [
    'gs-distrobox-oci-podman-registries.c',
    'gs-distrobox-oci-registry.c',
    'gs-plugin-distrobox-oci.c',
  ],
  install : true,
  install_dir: plugin_dir,
  c_args : cargs,
  dependencies : [plugin_libs],
)

install_data('org.gnome.Software.Plugin.DistroboxOci.gschema.xml',
  install_dir: join_paths(get_option('datadir'), 'glib-2.0/schemas')
)

metainfo = 'org.gnome.Software.Plugin.DistroboxOci.metainfo.xml'

i18n.merge_file(
  input: metainfo + '.in',
  output: metainfo,
  type: 'xml',
  po_dir: join_paths(meson.project_source_root(), 'po'),
  install: true,
  install_dir: join_paths(get_option('datadir'), 'metainfo')
)
