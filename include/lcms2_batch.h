/*
 * lcms2_batch.h -- ICC color management conversion table for Little CMS 2
 *
 * A batch table is an array of conversion rows.  Every row is the
 * five-column record required by the colour pipeline:
 *
 *     Image  -  Source ICC profile  -  Target ICC profile  -  Rendering
 *     intent (with black-point compensation)  -  Conversion result
 *
 * All rows are validated *before* any pixel is transformed
 * (cmsBatchValidate / cmsBatchRun).  Chains that share the same source
 * profile, target profile, intent, BPC setting and raster formats are
 * built once and reused by every row (and by every worker thread).
 *
 * The module is deliberately raster-only: image decoding (PNG/JPEG/...)
 * stays outside the library; the caller supplies packed raster buffers and
 * their cms TYPE_* format.  A small manifest driven front-end ships in
 * utils/cmsbatch for PPM/raw assets.
 *
 * This header is part of the public lcms2 API surface added on top of the
 * stock Little CMS library.
 */

#ifndef LCMS2_BATCH_H
#define LCMS2_BATCH_H

#include "lcms2.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Version of the batch table ABI. */
#define CMS_BATCH_API_VERSION 1

/* Maximum length of the human readable profile reference strings. */
#define CMS_BATCH_REF_LEN 160

/* ----------------------------------------------------------------------- */
/* Result / error codes (the "conversion result" column)                  */
/* ----------------------------------------------------------------------- */

typedef enum cmsBatchStatus_e {
    CMS_BATCH_OK = 0,              /* Row converted successfully            */
    CMS_BATCH_OK_WITH_WARNINGS = 1,/* Converted, but fallback/gamut notes    */

    CMS_BATCH_ERR_INVALID_ARGUMENT = 10, /* NULL request, bad dimensions etc. */
    CMS_BATCH_ERR_NO_SOURCE_ICC = 11,    /* No source ICC and strict mode set   */
    CMS_BATCH_ERR_SOURCE_PROFILE = 12,   /* Source ICC missing/corrupt/unusable */
    CMS_BATCH_ERR_TARGET_PROFILE = 13,   /* Target ICC missing/corrupt/unusable*/
    CMS_BATCH_ERR_INTENT = 14,           /* Unsupported rendering intent        */
    CMS_BATCH_ERR_FORMAT = 15,           /* Raster format / colourspace mismatch  */
    CMS_BATCH_ERR_VALIDATION = 17,       /* Table failed pre-conversion check   */
    CMS_BATCH_ERR_GAMUT_OOB = 18,        /* Out-of-gamut pixels under REJECT     */
    CMS_BATCH_ERR_GAMUT_CHECK = 19,       /* Gamut probe could not be constructed*/
    CMS_BATCH_ERR_TRANSFORM = 20,        /* Transform creation/execution failed  */
    CMS_BATCH_ERR_IO = 21,               /* Cannot read profile/image asset      */
    CMS_BATCH_ERR_THREAD = 22            /* Worker pool failure                 */
} cmsBatchStatus;

/* ----------------------------------------------------------------------- */
/* Out-of-gamut handling policy                                             */
/* ----------------------------------------------------------------------- */

typedef enum cmsBatchGamutPolicy_e {
    CMS_BATCH_GAMUT_CLIP = 0,
    /* Plain conversion: the LCMS pipeline clamps out-of-gamut colours into
       the target gamut.  No extra analysis pass (fastest path). */

    CMS_BATCH_GAMUT_REPORT = 1,
    /* Run the gamut probe, fill a per-pixel mask (1 = out of gamut) and
       count the offending pixels.  The output image holds the normal
       converted (clipped) values. */

    CMS_BATCH_GAMUT_MARK = 2,
    /* Like REPORT, but out-of-gamut pixels are overwritten in the output
       raster with the caller supplied marker colour (default magenta),
       so the report is directly visible in the rendered image. */

    CMS_BATCH_GAMUT_REJECT = 3
    /* Like REPORT, but the row result becomes CMS_BATCH_ERR_GAMUT_OOB when
       at least one pixel is out of gamut.  The output buffer still contains
       the converted raster for inspection. */
} cmsBatchGamutPolicy;

/* ----------------------------------------------------------------------- */
/* Table level flags                                                       */
/* ----------------------------------------------------------------------- */

#define CMS_BATCH_FLAG_STRICT_NO_SOURCE_ICC 0x00000001u
    /* A row without any source ICC is a validation error instead of being
       treated as sRGB (the default, colour-managed "untagged RGB == sRGB"
       convention). */

#define CMS_BATCH_FLAG_SERIAL               0x00000002u
    /* Never spawn worker threads, even when cmsBatchRun() is asked for
       automatic parallelism. */

#define CMS_BATCH_FLAG_NO_GAMUT_PROBE_CACHE 0x00000004u
    /* Reserved for future use; currently ignored. */

/* ----------------------------------------------------------------------- */
/* One table row request: the four input columns                           */
/* ----------------------------------------------------------------------- */

typedef struct cmsBatchRequest_s {

    /* ---- Column 1: Image ---------------------------------------------- */

    const char* imagePath;
    /* Optional provenance string (file name / manifest id).  The batch
       library never decodes image files itself; this is reported back in
       the record and used by the manifest front-end. */

    const void* pixels;
    /* Packed input raster.  Must stay valid until cmsBatchRun() returns. */

    cmsUInt32Number width;
    cmsUInt32Number height;
    /* Dimensions in pixels; both must be non-zero. */

    cmsUInt32Number inputFormat;
    /* LCMS raster format, e.g. TYPE_RGB_8, TYPE_BGR_8, TYPE_RGB_16,
       TYPE_GRAY_8.  Chunky (packed) formats only in this revision. */

    cmsUInt32Number inputRowBytes;
    /* Byte stride between rows.  0 means tightly packed
       (width * bytes-per-pixel). */

    /* ---- Column 2: Source ICC profile --------------------------------- */

    const char* sourceProfilePath;
    /* Path to an ICC file.  NULL or "" means "no embedded/side-car ICC". */

    const void* sourceProfileMem;
    cmsUInt32Number sourceProfileMemSize;
    /* ICC bytes in memory (used when sourceProfilePath is NULL).  The
       caller owns the buffer. */

    cmsHPROFILE sourceProfile;
    /* An already open profile handle.  Highest priority; the table never
       closes handles supplied by the caller. */

    /* ---- Column 3: Target ICC profile --------------------------------- */

    const char* targetProfilePath;
    const void* targetProfileMem;
    cmsUInt32Number targetProfileMemSize;
    cmsHPROFILE targetProfile;
    /* Same resolution rules as the source profile.  A target profile is
       mandatory for a conversion chain. */

    cmsUInt32Number outputFormat;
    /* LCMS raster format of the output, e.g. TYPE_RGB_8. */

    cmsUInt32Number outputRowBytes;
    /* Output row stride; 0 means tightly packed. */

    /* ---- Column 4: Intent + black point compensation + OOG policy ----- */

    cmsUInt32Number intent;
    /* cmsRenderingIntent: INTENT_PERCEPTUAL (0),
       INTENT_RELATIVE_COLORIMETRIC (1), INTENT_SATURATION (2),
       INTENT_ABSOLUTE_COLORIMETRIC (3). */

    cmsBool blackPointCompensation;
    /* TRUE adds cmsFLAGS_BLACKPOINTCOMPENSATION to the chain (BPC is
       applied on both links of the source -> target chain). */

    cmsBatchGamutPolicy gamutPolicy;
    /* Out-of-gamut handling, see cmsBatchGamutPolicy. */

    const cmsUInt16Number* markerColor;
    /* Optional cmsMAXCHANNELS (16) marker colour in 16-bit encoding used by
       CMS_BATCH_GAMUT_MARK.  NULL selects magenta (65535, 0, 65535 for the
       first three channels). */

    /* ---- Column 5a: Caller supplied result storage (optional) --------- */

    void* outputPixels;
    /* Output raster of width*height pixels in outputFormat with
       outputRowBytes stride.  If NULL the table allocates it and owns the
       memory until the table is destroyed (or the record is released for
       the one-shot API). */

    cmsUInt8Number* gamutMask;
    /* Optional width*height byte mask, one byte per pixel (1 = out of
       gamut).  If NULL and the policy needs a mask the table allocates
       one and owns it.  Ignored for CMS_BATCH_GAMUT_CLIP. */

} cmsBatchRequest;

/* ----------------------------------------------------------------------- */
/* One table row after validation / execution: request echo + result       */
/* ----------------------------------------------------------------------- */

typedef struct cmsBatchRecord_s {

    cmsUInt32Number index;
    /* Row position in the table (0 based). */

    /* ---- Echo of the key columns -------------------------------------- */

    const char* imagePath;
    cmsUInt32Number width;
    cmsUInt32Number height;
    cmsUInt32Number inputFormat;
    cmsUInt32Number outputFormat;

    char sourceProfileRef[CMS_BATCH_REF_LEN];
    char targetProfileRef[CMS_BATCH_REF_LEN];
    /* Human readable provenance, e.g. "/data/a.icc", "memory:1234",
       "handle:0x55...", "<none: sRGB fallback>". */

    cmsUInt32Number intent;
    cmsBool blackPointCompensation;
    cmsBatchGamutPolicy gamutPolicy;

    /* ---- Conversion result column ------------------------------------- */

    cmsBool validated;
    /* TRUE when the pre-conversion validation passed for this row. */

    cmsBatchStatus status;
    /* Per-row result code. */

    const char* message;
    /* Static, NUL terminated diagnostic string (never NULL). */

    cmsBool sourceUsedSrgbFallback;
    /* TRUE when the source had no ICC and the built-in sRGB profile was
       used (default non-strict behaviour). */

    cmsBool targetUsedSrgbFallback;
    /* Reserved: currently target absence is a validation error. */

    cmsUInt32Number totalPixels;
    /* width * height. */

    cmsUInt32Number oobPixelCount;
    /* Number of out-of-gamut pixels detected (0 for CLIP policy). */

    cmsUInt8Number* gamutMask;
    /* width*height mask when gamut analysis ran, otherwise NULL. */

    cmsBool maskOwnedByTable;
    /* TRUE when gamutMask was allocated by the table. */

    void* outputPixels;
    /* Converted raster. */

    cmsBool outputOwnedByTable;
    /* TRUE when outputPixels was allocated by the table. */

    double validateMs;
    /* Time spent validating/building the chain for this row. */

    double convertMs;
    /* Wall time spent transforming this row's pixels (bands run in
       parallel; this is the row wall time). */

    /* Internal use only. */
    void* _internal;

} cmsBatchRecord;

/* Opaque conversion table. */
typedef struct cmsBatchTable_s cmsBatchTable;

/* ----------------------------------------------------------------------- */
/* Table lifecycle                                                         */
/* ----------------------------------------------------------------------- */

/* Create an empty table with room for at least 'capacity' rows.
   'flags' is a bitwise OR of CMS_BATCH_FLAG_* (0 = defaults).
   Returns NULL on allocation failure. */
CMSAPI cmsBatchTable* CMSEXPORT cmsBatchTableCreate(cmsUInt32Number capacity,
                                                    cmsUInt32Number flags);

/* Destroy the table and every resource it owns (profiles it opened,
   transforms, allocated result rasters/masks, worker state).  Pointers
   previously obtained via cmsBatchTableGetRecord() become invalid. */
CMSAPI void CMSEXPORT cmsBatchTableDestroy(cmsBatchTable* table);

/* Append a row.  The request is copied by value (the referenced pixel and
   profile buffers are borrowed, not copied).  Returns the row index or -1
   if the table is full / the request is NULL. */
CMSAPI cmsInt32Number CMSEXPORT cmsBatchTableAdd(cmsBatchTable* table,
                                                 const cmsBatchRequest* request);

/* Number of rows currently in the table. */
CMSAPI cmsUInt32Number CMSEXPORT cmsBatchTableCount(const cmsBatchTable* table);

/* Borrow the record of row 'index'.  The pointer stays valid until the
   table is destroyed or the next cmsBatchRun() reuses result storage. */
CMSAPI const cmsBatchRecord* CMSEXPORT cmsBatchTableGetRecord(const cmsBatchTable* table,
                                                              cmsUInt32Number index);

/* ----------------------------------------------------------------------- */
/* Pre-conversion validation                                               */
/* ----------------------------------------------------------------------- */

/* Validate every row: argument ranges, raster formats, ICC availability
   and integrity (profiles are opened and the full source->target chain is
   built once, which also proves the intent/BPC combination is supported).
   On return every row carries validated/status/message and the chain cache
   is warm.  Returns CMS_BATCH_OK only when every row is valid; otherwise
   CMS_BATCH_ERR_VALIDATION and the offending rows have specific codes. */
CMSAPI cmsBatchStatus CMSEXPORT cmsBatchValidate(cmsBatchTable* table);

/* ----------------------------------------------------------------------- */
/* Execution                                                               */
/* ----------------------------------------------------------------------- */

/* Validate (always, before any pixel work) and convert all valid rows.
   nThreads: 0 = auto (one worker per available CPU, capped),
             1 = caller thread only,
             >1 = requested worker count (capped to the row-band job count).
   Row bands are distributed across a worker pool and chains are shared.
   Invalid rows are skipped and keep their validation result.
   Returns the most severe per-row status (CMS_BATCH_OK when all rows
   converted without a row-level error). */
CMSAPI cmsBatchStatus CMSEXPORT cmsBatchRun(cmsBatchTable* table,
                                            cmsUInt32Number nThreads);

/* ----------------------------------------------------------------------- */
/* One-shot convenience                                                    */
/* ----------------------------------------------------------------------- */

/* Build a one-row table, validate and run it.  On success *outRecord is
   filled with the row result; if the request did not supply output/mask
   buffers the returned record owns them and cmsBatchRecordRelease() must
   be called.  The returned record is independent of any table. */
CMSAPI cmsBatchStatus CMSEXPORT cmsBatchConvert(const cmsBatchRequest* request,
                                                 cmsBatchRecord* outRecord);

/* Release storage owned by a record produced by cmsBatchConvert().  Safe to
   call on a zero-initialised record.  Does nothing for records borrowed
   from a cmsBatchTable. */
CMSAPI void CMSEXPORT cmsBatchRecordRelease(cmsBatchRecord* record);

/* Human readable name for a status code (static storage). */
CMSAPI const char* CMSEXPORT cmsBatchStatusString(cmsBatchStatus status);

/* Number of logical CPUs this process may use (used by the auto threading
   decision; never less than 1). */
CMSAPI cmsUInt32Number CMSEXPORT cmsBatchAvailableThreads(void);

#ifdef __cplusplus
}
#endif

#endif /* LCMS2_BATCH_H */
