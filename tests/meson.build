config_test = executable(
  'test-config',
  'test-config.c',
  wl_proto_headers,
  link_with: [common, tokenize],
  dependencies: [pixman, xkb, fontconfig, wayland_client, fcft, tllist])

test('config', config_test)

if kitty_graphics
kitty_graphics_test = executable(
  'test-kitty-graphics',
  'test-kitty-graphics.c',
  '../kitty-graphics.c', '../base64.c', '../composed.c',
  srgb_funcs, wl_proto_headers,
  include_directories: include_directories('..'),
  link_with: [common],
  dependencies: [pixman, libpng, zlib, fcft, tllist, wayland_client, xkb, utf8proc, threads])

test('kitty-graphics', kitty_graphics_test, timeout: 120)
endif
