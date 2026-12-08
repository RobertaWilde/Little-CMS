# ICC Conversion Table (`lcms2_batch`)

The `lcms2_batch` module adds a batch ICC colour-management chain to Little
CMS 2. It turns the colour pipeline described by a production rendering
request into an explicit **conversion table**:

| Column | Field in `cmsBatchRequest` / `cmsBatchRecord` |
| --- | --- |
| Image | `pixels`, `width`, `height`, `inputFormat`, `inputRowBytes` (`imagePath` is provenance) |
| Source ICC | `sourceProfilePath` / `sourceProfileMem[Size]` / `sourceProfile` |
| Target ICC | `targetProfilePath` / `targetProfileMem[Size]` / `targetProfile` |
| Intent + BPC | `intent` (`cmsRenderingIntent` 0..3), `blackPointCompensation` |
| Out-of-gamut policy | `gamutPolicy` (`clip` / `report` / `mark` / `reject`) |
| Conversion result | `cmsBatchRecord.status`, `validated`, `oobPixelCount`, `gamutMask`, `outputPixels`, `convertMs`, `message` |

The public API is declared in `include/lcms2_batch.h` and implemented in
`src/cmsbatch.c` (compiled into `liblcms2`). The manifest front-end is
`utils/cmsbatch`.

## Why this fixes the colour mismatch

Images carrying an ICC profile were previously converted ad hoc: the chain
parameters (source/target profile, rendering intent, black-point
compensation) were easy to mismatch, damaged profiles could fail mid-batch
after some pixels had already been rendered, and out-of-gamut colours were
silently clipped. The table makes every chain parameter an explicit,
validated row and applies one consistent chain per row:

- source and target profiles are resolved from a file, a memory block or
  an open `cmsHPROFILE` handle;
- the rendering intent is passed straight to `cmsCreateTransform`
  (`INTENT_PERCEPTUAL`, `INTENT_RELATIVE_COLORIMETRIC`,
  `INTENT_SATURATION`, `INTENT_ABSOLUTE_COLORIMETRIC`);
- `blackPointCompensation = TRUE` adds `cmsFLAGS_BLACKPOINTCOMPENSATION`,
  which Little CMS applies to both links of the source → target chain;
- out-of-gamut colours are probed with the LCMS gamut-check pipeline
  (`cmsGetTransformGamutCheckPipeline` from a
  `cmsFLAGS_GAMUTCHECK` extended transform), producing an exact
  per-pixel mask and count;
- chains are cached by a fingerprint of both ICC profiles plus
  intent/BPC/raster formats, so 1000 rows sharing one chain build a single
  transform that is reused by every worker thread.

## Validation before conversion

`cmsBatchValidate(table)` (also invoked automatically by
`cmsBatchRun`) checks every row before any pixel is transformed:

1. non-zero dimensions and supported packed integer 8/16-bit formats;
2. legal intent (`0..3`) and gamut policy;
3. source/target ICC availability and integrity — files are opened, memory
   blocks are parsed, and the full source → target transform (and the
   gamut probe when requested) is actually built;
4. raster channel counts against the profile colour spaces.

Each row gets its own `cmsBatchRecord.status`; valid rows are converted,
invalid rows are skipped and keep a precise code
(`CMS_BATCH_ERR_NO_SOURCE_ICC`, `CMS_BATCH_ERR_SOURCE_PROFILE`,
`CMS_BATCH_ERR_TARGET_PROFILE`, `CMS_BATCH_ERR_IO`,
`CMS_BATCH_ERR_INTENT`, `CMS_BATCH_ERR_FORMAT`,
`CMS_BATCH_ERR_GAMUT_OOB`, ...). A single bad row never aborts the rest of
the table.

## Boundary behaviour

- **No ICC.** A row without any source profile uses the built-in sRGB
  profile (the standard “untagged RGB == sRGB” convention) and the record
  flags `sourceUsedSrgbFallback = TRUE` with status
  `CMS_BATCH_OK_WITH_WARNINGS`. Set `CMS_BATCH_FLAG_STRICT_NO_SOURCE_ICC`
  on the table to turn this into `CMS_BATCH_ERR_NO_SOURCE_ICC`.
- **Corrupted profile.** Unreadable/missing paths return `CMS_BATCH_ERR_IO`;
  files or memory that fail to open/link return
  `CMS_BATCH_ERR_SOURCE_PROFILE` / `CMS_BATCH_ERR_TARGET_PROFILE` (or
  `CMS_BATCH_ERR_FORMAT` for profiles that open with an illegal colour
  space, e.g. the shipped `testbed/bad_mpe.icc`). The row is rejected at
  validation and produces no output.
- **Out-of-gamut colours.** `CMS_BATCH_GAMUT_REPORT` fills a
  `width*height` mask (1 = out of gamut) and counts pixels while writing
  the normal clipped conversion; `CMS_BATCH_GAMUT_MARK` additionally paints
  offending pixels with the marker colour (default magenta
  `(255,0,255)` for RGB8); `CMS_BATCH_GAMUT_REJECT` fails the row with
  `CMS_BATCH_ERR_GAMUT_OOB` (the converted raster is still available for
  inspection); `CMS_BATCH_GAMUT_CLIP` uses the fast path without the probe.
- **Absolute colorimetric intent.** `INTENT_ABSOLUTE_COLORIMETRIC` (3) is
  accepted, validated and wired through the same chain; the test suite
  compares its output byte-for-byte (same handles) against a stock
  `cmsCreateTransform` reference with identical intent/BPC flags.

## Performance

Row bands are distributed across a pthread worker pool (auto = logical
CPUs, capped at 32; `nThreads = 1` or `CMS_BATCH_FLAG_SERIAL` forces the
caller thread). Transforms are reentrant for `cmsDoTransformLineStride`
(the one-pixel cache is stack-local per call), and the chain cache shares
one transform across all rows with identical keys.

Reference gate on a 16-core x86-64 container (Release/-O2, P3-ish → sRGB,
RGB8, relative intent + BPC):

```
1000 x 3840x2160 RGB8 conversions in ~8.5-10 s
(~8-10 ms/image, ~0.9-1.0 GPix/s aggregate)   # limit: 20 s
```

The gate is enforced by `testbed/testcms_batch.c` (T7; override with
`CMS_BATCH_PERF_LIMIT_MS`, skip with `CMS_BATCH_SKIP_PERF=1` or
`--quick`). The same workload is available from the CLI:

```sh
cmsbatch bench --images 1000 --width 3840 --height 2160
```

## CLI manifest

```csv
image,source_icc,target_icc,intent,bpc,gamut,output
photo.ppm,dtp.icc,sRGB.icc,relative,1,report,photo_out.ppm
untagged.ppm,,sRGB.icc,absolute,1,mark,untagged_out.ppm
```

- `intent`: `0..3` or `perceptual|relative|saturation|absolute`;
- `bpc`: `1/0/true/false`;
- `gamut`: `clip|report|mark|reject`;
- raster assets: binary PPM `P6` RGB8 or raw packed RGB8 (`.raw`/`.rgb`,
  supply `width`/`height` columns or use the library directly);
- `--report report.csv` writes one result row per manifest row, including
  status code, OOB count and per-row timing;
- the manifest is executed in bounded-memory chunks (`--chunk`, default 8).

```sh
cmsbatch --manifest manifest.csv --report report.csv --threads 8
```

## Tests

```sh
./configure && make && make check
# or directly:
cd testbed && LD_LIBRARY_PATH=../src/.libs ./testcms_batch
./testcms_batch --quick          # functional/edge cases only
```

The standalone test covers the record/table contract, byte-exact
equivalence with stock lcms transforms for all four intents, no-ICC
fallback (including strict mode and the one-shot API), corrupted/missing
profiles (memory + shipped `testbed` fixtures + mixed good/bad table),
all four gamut policies with a deterministic P3→sRGB out-of-gamut image,
a 1000-row table, and the 1000 × 4K performance gate. It is wired into
the autotools (`testbed/Makefile.am`), CMake/CTest
(`cmake/Lcms2Tests.cmake`, target `lcms2.testcms_batch`) and Meson
(`testbed/meson.build`) builds.

## One-shot API example

```c
#include "lcms2_batch.h"

cmsBatchRequest req;
cmsBatchRecord result;
memset(&req, 0, sizeof(req));
req.pixels = pixels;
req.width = 3840; req.height = 2160;
req.inputFormat = TYPE_RGB_8;
req.outputFormat = TYPE_RGB_8;
req.sourceProfilePath = "camera.icc";   /* NULL => sRGB fallback */
req.targetProfilePath = "display.icc";
req.intent = INTENT_RELATIVE_COLORIMETRIC;
req.blackPointCompensation = TRUE;
req.gamutPolicy = CMS_BATCH_GAMUT_REPORT;

cmsBatchStatus status = cmsBatchConvert(&req, &result);
if (status == CMS_BATCH_ERR_GAMUT_OOB ||
    result.status == CMS_BATCH_ERR_GAMUT_OOB)
    fprintf(stderr, "%u out-of-gamut pixels\n", result.oobPixelCount);
/* result.outputPixels / result.gamutMask are owned by the record here. */
cmsBatchRecordRelease(&result);
```

For repeated batches prefer a long-lived `cmsBatchTable`: add rows once,
call `cmsBatchValidate()` to inspect every row, then call
`cmsBatchRun(table, 0)` as many times as needed; the chain cache and the
worker scheduling are reused.
