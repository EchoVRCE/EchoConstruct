# Testing

One small suite covers the basics. All of it takes under 10 minutes; one change takes a minute or two.

```
ninja -C <build> echo_tests                          build what the tests run (a plain `ninja` builds only the editor and its tools)
tools\run_tests.ps1 -BuildDir <build>                release: everything, once
tools\run_tests.ps1 -BuildDir <build> -Changed       a small change: the tests that cover what you changed since main
tools\run_tests.ps1 -BuildDir <build> -Area quest    one area: a folder under src\ (`app` is src\shell-ui\app)
tools\run_tests.ps1 -BuildDir <build> -Only name     just these (-List prints the names)
```

`ECHO_BUILD_DIR` replaces `-BuildDir`. The game data is found beside the main checkout; `-Corpus` or `ECHO_CORPUS` names
another copy, and `ECHO_QUEST_PACKAGES` the Quest game's packages. Tests run below normal priority; with `-Normal` they run
at normal priority while no game runs, which a PC busy with other work needs.

Each test prints `PASS` or `FAIL`, its time and its last line of output; a failure also prints its first `FAIL` lines, and
its logs stay in `<build>\scratch\tmp\emk2\run_tests`. At most four run at once: three on the processor and one on the
graphics card, which waits while a game runs. Windows open on a hidden desktop. The run fails if a test wrote to the game
data or to the editor's settings.

## The basics and what covers them

| Basic | Row |
|---|---|
| Open a level | `edit_ops_tests`, `quest_open_tests` (a Quest level) |
| New map by clicking | `new_map_click_selftest` |
| Edit, copy, delete, undo, redo | `edit_ops_tests`, `e2e_flow_undo_session` |
| Save and reopen, damaged files | `persistence_tests`, `journal_splice_tests`, `page_text_selftest` (typed text is asked about) |
| Import a model, bake its light | `import6_tests`, `model_import_*`, `blank_bake_selftest` |
| PC export | `persistence_tests` (an unedited level exports the pinned bytes), `e2e_flow` (a new map through the shipped validator) |
| Quest export of one map | `quest_smoke_map` |
| Check map | `map_mistakes_tests`, `ready_rules_tests` |
| Scripts build and run | `script_dll_cache_tests` (PC), `quest_smoke_map` and `quest_script_step_tests` (headset), `script_drive_*`, `script_fingerprints` (the game's own) |
| Screens | `screens_page_selftest`, `canvas_bind_screens`, `stock_kiosk_offered` |
| Lighting | `blank_bake_selftest`, `quest_steps_tests` |
| Files from other people | `share_files_tests`, `map_changes_tests`, `nevr_trust_tests` |
| Publishing guard | `consent_tests` (only a deliberate yes), `publish_tests` and `nevrmap_writer_tests` (no game files go out) |
| Play, and the game install stays whole | `play_job_tests`, `maploader_host_test`, `local_maps_tests` |

`tests\tests.cmake` is the whole list. Rows marked `EXTRA` there run only by name: recovery after a graphics card reset,
the old layout's bars, and lights during a drag. Run them when you change that code.

## When to test

- Fixing a bug or adding a feature: build, run the test that covers it, and try the change in the editor once.
- Nothing covers it, and breaking it would lose work or ship a broken map: add one case to an existing suite.
- Do not test every option, message or layout, and do not write tests that check other tests.
- A test that takes over a minute, or fails now and then, gets fixed or deleted. A new row takes at most about 15 seconds.

## Adding a test

Add a case to the suite nearest to it. For a new suite, write `tests\<name>_main.cpp` with its own `main(int, char**)`
(nonzero exit on failure) and add two lines to `tests\tests.cmake`:

```
echo_suite(my_tests my_main.cpp)
echo_run(my_tests core_tests AREA quest my_tests <scratch>/my_tests)
```

`AREA` lists the `src\` modules whose changes make `-Changed` run it; `GPU` before `AREA` marks a test that draws,
`WARP` one that needs a graphics device but no pictures or lighting: it runs on the processor and leaves the card free. All
suites link into `core_tests.exe`: there is no library list to keep.

## Packages

`tools\check_package.ps1` checks a built package's files, `tools\privacy_check.py --root .` the source tree, and
`EchoConstruct.exe --portable-selftest` a package on any PC. Checking lifted game scripts is in
[tools/script-harness/VERIFY.md](../tools/script-harness/VERIFY.md).
