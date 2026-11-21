if tests
  run_tests = find_program('run_tests.sh')

  # The test scripts spell out their escape sequences as \xNN, which POSIX does
  # not require printf to understand : dash, /bin/sh on Debian and Ubuntu,
  # prints them verbatim. Find a shell that does understand them rather than
  # letting the scripts' shebang pick one.
  test_shell = ''
  foreach candidate : ['sh', 'bash', 'ksh', 'zsh']
    prog = find_program(candidate, required: false)
    if prog.found()
      res = run_command(prog, '-c', 'printf "\\x41"', check: false)
      if res.returncode() == 0 and res.stdout() == 'A'
        test_shell = prog.full_path()
        break
      endif
    endif
  endforeach
  if test_shell == ''
    error('no shell found whose printf understands \\xNN escapes')
  endif
  message('Shell used to run the test scripts: ' + test_shell)

  # Each script's output is piped through tytest and the resulting state
  # checksum compared against tests.results.
  #
  # LSAN_OPTIONS points at the shared suppressions file: EFL's eo keeps the
  # class structures and vtables of every class ever instantiated for the
  # life of the process, and eldbus retains the error strings of a failed
  # bus connection. Neither is a leak in the code under test, so tell
  # LeakSanitizer to skip them rather than aborting every run.
  lsan_env = {'LSAN_OPTIONS': 'suppressions=' + meson.current_source_dir() / 'lsan.supp'}

  test('escape-codes',
       run_tests,
       args: ['-v',
              '-t', tytest.full_path(),
              '-r', meson.current_source_dir() / 'tests.results',
              '-d', meson.current_source_dir(),
              '-s', test_shell],
       env: lsan_env,
       depends: tytest,
       workdir: meson.current_source_dir(),
       timeout: 300)

  # Replayed with tiny reads, so every escape sequence and every multibyte
  # character straddles a read boundary. Results must match the run above.
  foreach chunk : ['1', '3', '7']
    test('escape-codes-chunk' + chunk,
         run_tests,
         args: ['-v',
                '-t', tytest.full_path(),
                '-r', meson.current_source_dir() / 'tests.results',
                '-d', meson.current_source_dir(),
                '-s', test_shell,
                '--chunk=' + chunk],
         env: lsan_env,
         depends: tytest,
         workdir: meson.current_source_dir(),
         timeout: 600)
  endforeach

  # Again with the vector kernels off, so the scalar path -- what non-NEON
  # targets run -- has end-to-end coverage too.
  test('escape-codes-scalar',
       run_tests,
       args: ['-v',
              '-t', tytest.full_path(),
              '-r', meson.current_source_dir() / 'tests.results',
              '-d', meson.current_source_dir(),
              '-s', test_shell],
       env: {'TERMINOLOGY_SIMD_DISABLE': '1'} + lsan_env,
       depends: tytest,
       workdir: meson.current_source_dir(),
       timeout: 300)

  # The in-process C unit tests compiled into tytest itself.
  test('unit', tytest, args: ['all'], env: lsan_env, timeout: 120)
  test('unit-scalar', tytest, args: ['all'],
       env: {'TERMINOLOGY_SIMD_DISABLE': '1'} + lsan_env, timeout: 120)

  # The generated table must stay in step with the terminfo it comes from.
  python3_opt = find_program('python3', required: false)
  if python3_opt.found()
    test('tcap-table',
         python3_opt,
         args: [meson.project_source_root() / 'tools' / 'terminfo_tcap.py',
                '--check',
                meson.project_source_root() / 'data' / 'terminfo' / 'terminology.terminfo',
                meson.project_source_root() / 'src' / 'bin' / 'termptytcap.h'])
  endif

  if host_os == 'linux'
    # Starts tymuxd with a shell and drives tymux through pseudo terminals.
    test('tymux',
         find_program('python3'),
         args: [files('tymux.py'), tymux.full_path()],
         depends: [tymux, tymuxd],
         timeout: 120)

    test('tymux-newtab-ui',
         find_program('python3'),
         args: [files('tymux_newtab_ui.py'), terminology_exe.full_path()],
         depends: [terminology_exe, tymuxd],
         env: lsan_env,
         timeout: 60)

    # Drives a real tymuxd through the native client built into tytest.
    test('tymux-live',
         tytest,
         args: ['tymux_live_backlog', 'tymux_live_pages',
                'tymux_live_pages_busy', 'tymux_live_window',
                'tymux_live_compress', 'tymux_live_resize_no_dup',
                'tymux_live_clear', 'tymux_live_scrollback_config',
                'tymux_live_scrollback_zero', 'tymux_live_fd_budget',
                'tymux_live_fd_starved',
                'tymux_live_page_async', 'tymux_live_paste',
                'tymux_live_pages_read_only'],
         depends: [tymuxd],
         timeout: 120)
    # Waits for the daemon to find its session quiet: apart, so that it
    # runs alongside the other live tests.
    test('tymux-live-quiet',
         tytest,
         args: ['tymux_live_focus_restores'],
         depends: [tymuxd],
         timeout: 120)
  endif
endif

if benchmarks
  python3 = find_program('python3')
  bench_corpus_dir = meson.current_build_dir()

  # Generated rather than committed: megabytes of derived data, and the
  # generator is deterministic so the bytes are reproducible. It writes to
  # @OUTDIR@ so that what it produces is what 'output' declares.
  bench_corpus = custom_target('bench-corpus',
      output: ['fill', 'hyperlink', 'insert', 'insert-mode', 'long-lines', 'plain-ascii', 'rep', 'scroll', 'scroll-region', 'sgr', 'strings', 'unicode'],
      command: [python3,
                meson.current_source_dir() / 'bench' / 'gen_corpus.py',
                '@OUTDIR@'],
      build_by_default: false)

  bench_corpora = [bench_corpus_dir / 'fill',
                   bench_corpus_dir / 'hyperlink',
                   bench_corpus_dir / 'insert',
                   bench_corpus_dir / 'insert-mode',
                   bench_corpus_dir / 'long-lines',
                   bench_corpus_dir / 'plain-ascii',
                   bench_corpus_dir / 'rep',
                   bench_corpus_dir / 'scroll',
                   bench_corpus_dir / 'scroll-region',
                   bench_corpus_dir / 'sgr',
                   bench_corpus_dir / 'unicode']

  # Run with `meson test --benchmark`.
  benchmark('pty-intake',
            tybench,
            args: ['-i', '5'] + bench_corpora,
            depends: bench_corpus,
            timeout: 600)

  # With the default scrollback of the configuration, rather than the 50
  # lines of the test terminal.
  benchmark('pty-intake-scrollback-2000',
            tybench,
            args: ['-i', '5', '-s', '2000'] + bench_corpora,
            depends: bench_corpus,
            timeout: 600)

  # Sequences split over many small reads, as from a slow writer.
  benchmark('pty-intake-small-reads',
            tybench,
            args: ['-i', '5', '-c', '3',
                   bench_corpus_dir / 'strings'],
            depends: bench_corpus,
            timeout: 600)
  if host_os == 'linux'
    # tybenchd is only built with the benchmarks, so this check lives here.
    test('tybenchd-kill',
         python3,
         args: [files('tybenchd_kill.py'), tybenchd.full_path()],
         depends: tybenchd,
         timeout: 120)
    test('tybenchd-reset',
         python3,
         args: [files('tybenchd_reset.py'), tybenchd.full_path()],
         depends: tybenchd,
         timeout: 120)
    benchmark('tymuxd-throughput',
              tybenchd,
              args: ['-i', '5', '1000000'],
              depends: tymuxd,
              timeout: 600)
  endif
endif
