project('swallow', 'c', default_options: ['warning_level=2', 'c_std=gnu11'])

fuse = dependency('fuse3')
wl_client = dependency('wayland-client')
threads = dependency('threads')

scanner = find_program(dependency('wayland-scanner', native: true).get_variable('wayland_scanner'))
proto_xml = files('wlr-data-control-unstable-v1.xml')
proto_h = custom_target('data-control-h', input: proto_xml,
  output: '@BASENAME@-client-protocol.h', command: [scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
proto_c = custom_target('data-control-c', input: proto_xml,
  output: '@BASENAME@-protocol.c', command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

executable('files2clip', 'main.c', 'swallow.c', proto_c, proto_h,
  dependencies: [fuse, wl_client, threads])
