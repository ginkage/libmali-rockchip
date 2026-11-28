# The gbm functions that might be missing
gbm_check_funcs = [
  'gbm_bo_get_modifier',
  'gbm_bo_create_with_modifiers',
  'gbm_bo_create_with_modifiers2',
  'gbm_surface_create_with_modifiers',
  'gbm_surface_create_with_modifiers2',
]

libhook_cflags = [
  '-DLIBMALI_SO="libmali.so.' + mali_version.split('.')[0] + '"',
]

libhook_dep = [
  dependency('threads'),
  cc.find_library('dl', required : false),
  dependency('libdrm', version : '>= 2.4.0'),
]

libhook_inc = []

if has_gbm
  # Add hooks to support new GBM APIs
  libhook_inc += include_directories('..' / gbm_headers.keys()[0])
  libhook_cflags += '-DHAS_GBM'
  foreach symbol : gbm_check_funcs
    if cc.has_function(symbol, dependencies : mali)
      libhook_cflags += '-DHAS_' + symbol
    endif
  endforeach
endif

if has_egl
  # Add hooks to support default winsys
  libhook_inc += include_directories('../include')
  libhook_cflags += '-DHAS_EGL'
endif

libhook_src = ['hook.c']
libhook_link = [libmali]

if glvnd
  # Make the hook library a glvnd EGL vendor: see egl_vendor.c
  app_config = get_option('sysconfdir') / 'mali' / 'app.json'
  if not app_config.startswith('/')
    app_config = get_option('prefix') / app_config
  endif

  libapp_config = static_library(
    'app_config',
    'app_config.c',
    gnu_symbol_visibility : 'hidden',
    pic : true)

  libhook_src += 'egl_vendor.c'
  libhook_cflags += '-DMALI_APP_CONFIG="' + app_config + '"'
  libhook_dep += dependency('libglvnd', version : '>= 1.2.0')
  libhook_link += libapp_config

  test('app_config', executable('test_app_config',
    'tests/test_app_config.c',
    link_with : libapp_config))
endif

libhook = shared_library(
  'mali-hook',
  libhook_src,
  c_args : libhook_cflags,
  include_directories : libhook_inc,
  dependencies : libhook_dep,
  link_with : libhook_link,
  # The hook's own references to the functions it overrides must not bind to
  # glvnd's libEGL, which exports the same names when this is a glvnd vendor.
  link_args : ['-Wl,-Bsymbolic-functions'],
  install : true,
  version : mali_version)

libhook_ldflags = ['-L${libdir}', '-lmali-hook']

# A dummy library to ensure that the hook library would not be removed as unused
libinjector = static_library(
  'mali-hook-injector',
  'injector.c',
  install : true,
  install_rpath : '$ORIGIN')

# Ensure that the hook library would not be removed as unused
libhook_ldflags += \
  ['-Wl,--whole-archive', '-lmali-hook-injector', '-Wl,--no-whole-archive']
