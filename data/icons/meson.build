# Only the icons of the identity being built (#73): the Flatpak exports files
# named after the app ID, and a distro install must not ship another app's icon.
install_data(
  'hicolor/scalable/apps/@0@.svg'.format(application_id),
  install_dir: calendar_datadir / 'icons' / 'hicolor' / 'scalable' / 'apps'
)
install_data(
  'hicolor/symbolic/apps/@0@-symbolic.svg'.format(application_id),
  install_dir: calendar_datadir / 'icons' / 'hicolor' / 'symbolic' / 'apps'
)
