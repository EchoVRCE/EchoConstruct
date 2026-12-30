Lighting fits shipped with the editor (ui/lighting_derivation.hpp `shipped_lighting`, ui/derived_lighting.hpp
`shipped_lighting_dir`). Releases install them at bake/derived_lighting; the editor reads a shipped fit before its
per-machine cache, so a stock level, and every template map made from it, bakes the same row on every machine without
solving on the user's PC. Light > Solve lighting (slow) still solves a level on the user's PC.

What is here:
- `<stock lightmap sha256, 32 hex>-m<fit method>-<law_fit_key, 16 hex>.lighting`: one per `fitted` level, exactly what
  the editor's own solve writes. Each holds only the level's name, the stock lightmap's digest, the law key and the
  fitted numbers (`lighting_sidecar_text`); no game file and no value copied from one.
- `fits.tsv`: the manifest. Its header records the key scheme, `law_key`, `law_row_sha256` (the trimmed `*` row of
  data/bake_calibration.tsv), the fit method, the light baker, `fit_code` (the build-time hash of the fit sources)
  and `fit_code_proof`; one row per level of registry/level_roster.tsv says `fitted`, `refused`, `unsolved` or
  `no_stock_lightmap`.
- `unsolved_approved.tsv`: the maintainers' approvals for levels that ship `unsolved` (level, the manifest's law_key, date,
  reason). Empty by default. Rows are added by hand; no tool does it.

Regenerate after any change to the law, the fit method, the light baker or the fit sources, on a PC with a ray tracing card (no
game running):

    tools\ship_lighting_fits.ps1 -BuildDir <build> -Corpus <game corpus> -Stage <scratch on D:> -Install data\derived_lighting

It runs `bake_calib_tests --solve-level` per level and writes fits.tsv with `--fit-manifest`. A commit that bumps
`kBakerVersion` or `kLightFitMethodVersion`, or edits the `*` row, lands only with regenerated fits (the landing gate,
LIGHTING-FIT-SHIP 4.7). A change to the fit code alone can instead be proven with `-Proof` (one level, every stage,
byte-identical). Some fitted levels ship older values than today's solver gives, on purpose:
tools/lighting_ship/kept_on_purpose.tsv names them with the reason. The proof never uses them and lists them as not
proven. A full batch replaces the kept values, so check the new ones against the reasons there first.

Never edit these files by hand. A hand edit of `#fit_code` or `#fit_code_proof` is a check bypass: those headers are
how the package and landing checks know the fits came from this code.

When the fits are stale, `tools\check_package.ps1` fails the package with a `FAIL fits:` line: a fit under another
law key, a `*` row that differs from `#law_row_sha256`, or a fit method, light baker or fit code that differs from
the marker compiled into EchoConstruct.exe (`tools\check_fit_marker.ps1 -Exe <exe>` prints it). It also fails a
missing manifest, a roster level the manifest lacks, zero fitted levels, a refusal that is not deterministic, and an
unsolved level without an approval row.
