project('rotar-flotante', 'c',
  version: '1',
  license: 'GPL-3.0-only',
  default_options: [
    'c_std=c11',
    'warning_level=2',
  ])

gtk4_dep = dependency('gtk4')
layer_shell_dep = dependency('gtk4-layer-shell-0')  # el .pc de gtk4-layer-shell-dev se llama -0

rotar = executable(
  'rotar-flotante',
  'rotar-flotante.c',
  dependencies: [gtk4_dep, layer_shell_dep],
  c_args: [
    '-DG_LOG_DOMAIN="rotar-flotante"',
  ],
  install: true,
  install_dir: '/usr/bin',
)

# Servicio de usuario: arranca con la sesión gráfica (graphical-session.target lo alcanza
# gnome-session/phosh). Si el proceso revienta, revienta él solo: NUNCA dentro de phosh.
install_data('rotar-flotante.service',
  install_dir: '/usr/lib/systemd/user')