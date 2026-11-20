simd_sources = ['simd/simd.c',
                'simd/simd_scalar.c',
                'simd/simd_neon.c',
                'simd/simd_sse2.c',
                'simd/simd_avx2.c',
                'simd/simd.h']

# X11 colour names for the OSC 10/11/12 parsers
color_names = custom_target('color_names.c',
                            input: 'color_names.gperf',
                            output: 'color_names.c',
                            capture: true,
                            command: [find_program('gperf'), '--ignore-case', '@INPUT@'])

# X11 keysym names for the kitty keyboard protocol encoder
keyin_keysyms = custom_target('keyin_keysyms_table.c',
                              input: 'keyin_keysyms.gperf',
                              output: 'keyin_keysyms_table.c',
                              capture: true,
                              command: [find_program('gperf'), '@INPUT@'])

terminology_sources = ['private.h',
                       'color_names.h', color_names,
                       'about.c', 'about.h',
                       'colors.c', 'colors.h',
                       'config.c', 'config.h',
                       'controls.c', 'controls.h',
                       'ipc.c', 'ipc.h',
                       'keyin.c', 'keyin.h',
                       'keyin_encode.c', 'keyin_encode.h',
                       keyin_keysyms,
                       'keyin_keysyms.c', 'keyin_keysyms.h',
                       'keyin_kitty.c', 'keyin_kitty.h',
                       'main.c', 'main.h',
                       'media.c', 'media.h',
                       'options.c', 'options.h',
                       'options_font.c', 'options_font.h',
                       'options_theme.c', 'options_theme.h',
                       'options_themepv.c', 'options_themepv.h',
                       'options_background.c', 'options_background.h',
                       'options_colors.c', 'options_colors.h',
                       'options_behavior.c', 'options_behavior.h',
                       'options_keys.c', 'options_keys.h',
                       'options_mouse.c', 'options_mouse.h',
                       'options_elm.c', 'options_elm.h',
                       'sel.c', 'sel.h',
                       'miniview.c', 'miniview.h',
                       'termio.c', 'termio.h',
                       'termcmd.c', 'termcmd.h',
                       'term_container.h', 'termsrv_types.h',
                       'termiointernals.c', 'termiointernals.h',
                       'termiolink.c', 'termiolink.h',
                       'termpty.c', 'termpty.h',
                       'termptydbl.c', 'termptydbl.h',
                       'termptytcap.h',
                       'termptyesc.c', 'termptyesc.h',
                       'termptyops.c', 'termptyops.h',
                       'termptygfx.c', 'termptygfx.h',
                       'termptynotify.c', 'termptynotify.h',
                       'termptystatus.c', 'termptystatus.h',
                       'termptyext.c', 'termptyext.h',
                       'backlog.c', 'backlog.h',
                       'backlog_store.c', 'backlog_store.h',
                       'backlog_compress.c', 'backlog_compress.h',
                       'backlog_view.c', 'backlog_view.h',
                       'backlog_window.h',
                       'md5.c', 'md5.h',
                       'utils.c', 'utils.h',
                       'utf8.c', 'utf8.h',
                       simd_sources,
                       'win.c', 'win.h',
                       'theme.c', 'theme.h',
                       'extns.c', 'extns.h',
                       'gravatar.c', 'gravatar.h',
                       'tty_keys.h',
                       'sb.c', 'sb.h',
                       'uri_decode.c', 'uri_decode.h']

if host_os == 'linux'
  terminology_sources += ['termsrv.c', 'termsrv.h',
                          'termtymux.c', 'termtymux.h']
endif

tybg_sources = ['tycommon.c', 'tycommon.h', 'tybg.c']
tyalpha_sources = ['tycommon.c', 'tycommon.h', 'tyalpha.c']
typop_sources = ['tycommon.c', 'tycommon.h', 'typop.c']
tyq_sources = ['tycommon.c', 'tycommon.h', 'tyq.c']
tycat_sources = ['tycommon.c', 'tycommon.h', 'tycat.c', 'extns.c', 'extns.h']
tyls_sources = ['extns.c', 'extns.h', 'tyls.c', 'tycommon.c', 'tycommon.h']
tysend_sources = ['tycommon.c', 'tycommon.h', 'tysend.c']
tyfuzz_sources = [color_names,
                  'termptyesc.c', 'termptyesc.h',
                  'backlog.c', 'backlog.h',
                  'backlog_store.c', 'backlog_store.h',
                  'backlog_compress.c', 'backlog_compress.h',
                  'backlog_view.c', 'backlog_view.h',
                  'termptyops.c', 'termptyops.h',
                  'termptydbl.c', 'termptydbl.h',
                  'termptynotify.c', 'termptynotify.h',
                  'termptystatus.c', 'termptystatus.h',
                  'termptytcap.h',
                  'termptyext.c', 'termptyext.h',
                  'termptygfx.c', 'termptygfx.h',
                  'termpty.c', 'termpty.h',
                  'termiointernals.c', 'termiointernals.h',
                  'termiolink.c', 'termiolink.h',
                  'config.c', 'config.h',
                  'colors.c', 'colors.h',
                  'sb.c', 'sb.h',
                  'theme.h',
                  'utils.c', 'utils.h',
                  'utf8.c', 'utf8.h',
                  simd_sources,
                  'uri_decode.c', 'uri_decode.h',
                  'tytest_common.c', 'tytest_common.h',
                  'tyfuzz.c']
tytest_sources = [color_names,
                  'termptyesc.c', 'termptyesc.h',
                  'backlog.c', 'backlog.h',
                  'backlog_store.c', 'backlog_store.h',
                  'backlog_compress.c', 'backlog_compress.h',
                  'backlog_view.c', 'backlog_view.h',
                  'termptyops.c', 'termptyops.h',
                  'termptydbl.c', 'termptydbl.h',
                  'termptynotify.c', 'termptynotify.h',
                  'termptystatus.c', 'termptystatus.h',
                  'termptytcap.h',
                  'termptyext.c', 'termptyext.h',
                  'termptygfx.c', 'termptygfx.h',
                  'termpty.c', 'termpty.h',
                  'termiointernals.c', 'termiointernals.h',
                  'termiolink.c', 'termiolink.h',
                  'config.c', 'config.h',
                  'colors.c', 'colors.h',
                  'extns.c', 'extns.h',
                  'sb.c', 'sb.h',
                  'utf8.c', 'utf8.h',
                  simd_sources,
                  'utils.c', 'utils.h',
                  'theme.h',
                  'md5.c', 'md5.h',
                  'unit_tests.h',
                  'uri_decode.c', 'uri_decode.h',
                  'tytest_common.c', 'tytest_common.h',
                  'tytest_percent_decode.c',
                  'tytest_backlog_window.c',
                  'keyin_encode.c', 'keyin_encode.h',
                  keyin_keysyms,
                  'keyin_keysyms.c', 'keyin_keysyms.h',
                  'keyin_kitty.c', 'keyin_kitty.h',
                  'tty_keys.h', 'tytest_keyin.c',
                  'tytest.c', 'tytest.h']
tybench_sources = [color_names,
                  'termptyesc.c', 'termptyesc.h',
                  'backlog.c', 'backlog.h',
                  'backlog_store.c', 'backlog_store.h',
                  'backlog_compress.c', 'backlog_compress.h',
                  'backlog_view.c', 'backlog_view.h',
                  'termptyops.c', 'termptyops.h',
                  'termptydbl.c', 'termptydbl.h',
                  'termptynotify.c', 'termptynotify.h',
                  'termptystatus.c', 'termptystatus.h',
                  'termptytcap.h',
                  'termptyext.c', 'termptyext.h',
                  'termptygfx.c', 'termptygfx.h',
                  'termpty.c', 'termpty.h',
                  'termiointernals.c', 'termiointernals.h',
                  'termiolink.c', 'termiolink.h',
                  'config.c', 'config.h',
                  'colors.c', 'colors.h',
                  'sb.c', 'sb.h',
                  'theme.h',
                  'utils.c', 'utils.h',
                  'utf8.c', 'utf8.h',
                  simd_sources,
                  'uri_decode.c', 'uri_decode.h',
                  'tytest_common.c', 'tytest_common.h',
                  'tybench.c']

if host_os == 'linux'
  tytest_sources += ['termsrv.c', 'termsrv.h', 'termtymux.c', 'termtymux.h',
                     'termd_tymux.c', 'termd_tymux.h',
                     'tytest_tymux.c', 'tytest_tymux.h']
endif

terminology_exe = executable('terminology',
           terminology_sources,
           edj_targets,
           install: true,
           include_directories: config_dir,
           dependencies: terminology_dependencies)
executable('tybg',
           tybg_sources,
           install: true,
           include_directories: config_dir,
           dependencies: terminology_dependencies)
executable('tyalpha',
           tyalpha_sources,
           install: true,
           include_directories: config_dir,
           dependencies: terminology_dependencies)
executable('typop',
           typop_sources,
           install: true,
           include_directories: config_dir,
           dependencies: terminology_dependencies)
executable('tyq',
           tyq_sources,
           install: true,
           include_directories: config_dir,
           dependencies: terminology_dependencies)
executable('tycat',
           tycat_sources,
           install: true,
           include_directories: config_dir,
           dependencies: terminology_dependencies)
executable('tyls',
           tyls_sources,
           install: true,
           include_directories: config_dir,
           dependencies: terminology_dependencies)
executable('tysend',
           tysend_sources,
           install: true,
           include_directories: config_dir,
           dependencies: terminology_dependencies)

if host_os == 'linux'
  tymuxd_sources = ['tymuxd.c',
                    'tymuxd_stubs.c',
                    'color_names.h', color_names,
                    'termd_tymux.c', 'termd_tymux.h',
                    'backlog_store.c', 'backlog_store.h',
                    'backlog_compress.c', 'backlog_compress.h',
                    'backlog_view.c', 'backlog_view.h',
                    'termsrv.c', 'termsrv.h',
                    'termpty.c', 'termpty.h',
                    'termptydbl.c', 'termptydbl.h',
                    'termptyesc.c', 'termptyesc.h',
                    'termptyops.c', 'termptyops.h',
                    'termptygfx.c', 'termptygfx.h',
                    'termptyext.c', 'termptyext.h',
                    'termptystatus.c', 'termptystatus.h',
                    'backlog.c', 'backlog.h',
                    'colors.c', 'colors.h',
                    'config.c', 'config.h',
                    'sb.c', 'sb.h',
                    'utf8.c', 'utf8.h',
                    'utils.c', 'utils.h',
                    'uri_decode.c', 'uri_decode.h',
                    simd_sources]
  # With no textgrid to hold the palette, the escape sequence parser gets it
  # from tymuxd_stubs.c, to map true colors and answer color queries; the
  # same goes for the background and cursor colors.
  tymuxd = executable('tymuxd',
                      tymuxd_sources,
                      c_args: ['-Devas_object_textgrid_palette_get=tymuxd_textgrid_palette_get',
                               '-Dedje_object_color_class_get=tymuxd_edje_object_color_class_get',
                               '-Dedje_object_color_class_set=tymuxd_edje_object_color_class_set'],
                      install: true,
                      include_directories: config_dir,
                      dependencies: terminology_dependencies)
  tymux = executable('tymux',
                     ['tymux.c', 'termsrv.c', 'termsrv.h'],
                     install: true,
                     include_directories: config_dir,
                     dependencies: [eina_dep, ecore_dep])
endif

if fuzzing
  executable('tyfuzz',
             tyfuzz_sources,
             install: false,
             include_directories: config_dir,
             c_args: '-DBINARY_TYFUZZ=1',
             dependencies: terminology_dependencies)

  # The colour-parser fuzzer wants libFuzzer, which ships with clang only,
  # so the target only exists under clang. has_link_argument() cannot be
  # used for -fsanitize=fuzzer: its probe has a main() that conflicts with
  # libFuzzer's own FuzzerMain.o.
  # termiolink.c compiled with BINARY_TYFUZZ_COLOR_PARSER drops the EFL
  # parts of termio_color_find() and exposes LLVMFuzzerTestOneInput().
  # Under afl-clang-fast, -fsanitize=fuzzer links AFL++'s own driver, and
  # that compiler instruments the code itself: passing -fsanitize=
  # fuzzer-no-link would pile clang's sancov on top, and its module
  # constructors call runtime functions AFL++ does not define.
  cc_is_afl = false
  foreach cmd : cc.cmd_array()
    if cmd.contains('afl-clang')
      cc_is_afl = true
    endif
  endforeach
  if cc.get_id() == 'clang' and cc.has_argument('-fsanitize=fuzzer-no-link')
    if not cc_is_afl
      # stack-depth is switched off explicitly: -fsanitize=fuzzer-no-link
      # turns it on, its __sancov_lowest_stack variable is defined by
      # libFuzzer's runtime but not by AFL++'s libAFLDriver, and recent
      # clangs forbid declaring it in user code.
      tyfuzz_color_parser_c_args = ['-DBINARY_TYFUZZ_COLOR_PARSER=1',
                                    '-fsanitize=fuzzer-no-link',
                                    '-fno-sanitize-coverage=stack-depth']
    else
      tyfuzz_color_parser_c_args = ['-DBINARY_TYFUZZ_COLOR_PARSER=1']
    endif
    tyfuzz_color_parser = executable('tyfuzz-color-parser',
                                     ['termiolink.c', 'termiolink.h',
                                      'sb.c', 'sb.h'],
                                     install: false,
                                     include_directories: config_dir,
                                     c_args: tyfuzz_color_parser_c_args,
                                     link_args: ['-fsanitize=fuzzer'],
                                     dependencies: terminology_dependencies)
    if not cc_is_afl
      # A short libFuzzer run, from scratch each time. No corpus directory
      # is passed: which one exists and whether libFuzzer may create it
      # varies across libFuzzer builds.
      test('fuzz-color-parser', tyfuzz_color_parser,
           args: ['-max_total_time=30', '-print_final_stats=1'],
           timeout: 120,
           suite: 'fuzzing')
    endif
  endif
endif
if tests
  tytest = executable('tytest',
             tytest_sources,
             install: true,
             include_directories: config_dir,
             c_args: '-DBINARY_TYTEST=1',
             dependencies: [terminology_dependencies, dependency('threads')])
endif

if benchmarks
  # BINARY_TYFUZZ for the headless setup, BINARY_TYBENCH to keep eina logging
  # compiled in so the numbers include what it costs.
  tybench = executable('tybench',
             tybench_sources,
             install: false,
             include_directories: config_dir,
             c_args: ['-DBINARY_TYFUZZ=1', '-DBINARY_TYBENCH=1'],
             dependencies: terminology_dependencies)
  if host_os == 'linux'
    tybenchd = executable('tybenchd',
                          ['tybenchd.c', 'termsrv.c', 'termsrv.h',
                           'config.c', 'config.h', 'colors.c', 'colors.h'],
                          install: false,
                          include_directories: config_dir,
                          dependencies: terminology_dependencies)
  endif
endif
