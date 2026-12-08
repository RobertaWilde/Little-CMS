/*
 * cmsbatch.c -- ICC conversion table for Little CMS 2
 *
 * Implements the "Image - Source profile - Target profile - Intent
 * (with black point compensation) - Conversion result" table described in
 * lcms2_batch.h.
 *
 * Pipeline summary
 * ----------------
 *  1. cmsBatchTableAdd() stores one request row.
 *  2. cmsBatchValidate() resolves every ICC source/target (path, memory or
 *     open handle), checks raster formats against the profile colour
 *     spaces, checks the intent/range and builds the source->target
 *     transform.  Chains are cached by a fingerprint of both profiles plus
 *     intent/BPC/formats, so a 1000-image table with a shared chain creates
 *     exactly one transform.  A gamut probe (lcms gamut-check pipeline) is
 *     built only for rows that need out-of-gamut reporting.
 *  3. cmsBatchRun() re-validates, then distributes row bands over a small
 *     pthread pool.  Every band calls cmsDoTransformLineStride() on the
 *     shared (thread-safe) transform; gamut analysis evaluates the cached
 *     gamut marker pipeline per pixel and produces a mask/count.
 *
 * The file is plain C99.  POSIX threads are used on Unix-like systems;
 * other platforms fall back to a serial execution path.
 */

#include "lcms2_batch.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <errno.h>

#if !defined(_WIN32) && (defined(__unix__) || defined(__APPLE__) || defined(__linux__) || defined(__posix__))
#define CMS_BATCH_HAVE_PTHREAD 1
#include <pthread.h>
#include <unistd.h>
#endif

/* ----------------------------------------------------------------------- */
/* Constants and small helpers                                             */
/* ----------------------------------------------------------------------- */

#define CMS_BATCH_BAND_ROWS      64u
#define CMS_BATCH_MAX_WORKERS    32u
#define CMS_BATCH_ERRTEXT_LEN    1024

static double BatchNowMs(void)
{
#if defined(CLOCK_MONOTONIC)
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double) ts.tv_sec * 1000.0 + (double) ts.tv_nsec / 1.0e6;
#else
    return (double) time(NULL) * 1000.0;
#endif
}

static void BatchCopyRef(char* dst, size_t dstSize, const char* src)
{
    if (dstSize == 0) return;
    if (src == NULL) { dst[0] = '\0'; return; }
    strncpy(dst, src, dstSize - 1);
    dst[dstSize - 1] = '\0';
}

/* FNV-1a 64 bit fingerprint of a serialized profile.  Two opens of the same
 * ICC bytes (file or memory) serialize identically, which is what the chain
 * cache uses to share transforms across rows. */
static cmsUInt64Number BatchProfileFingerprint(cmsHPROFILE hProfile)
{
    cmsUInt32Number needed = 0;
    cmsUInt8Number* buffer;
    cmsUInt32Number size = 0;
    cmsUInt64Number hash = 1469598103934665603ULL;
    cmsUInt32Number i;

    if (hProfile == NULL) return 0;

    if (!cmsSaveProfileToMem(hProfile, NULL, &needed) || needed == 0)
        return 0;

    buffer = (cmsUInt8Number*) malloc(needed);
    if (buffer == NULL) return 0;

    size = needed;
    if (cmsSaveProfileToMem(hProfile, buffer, &size)) {
        for (i = 0; i < size; i++) {
            hash ^= (cmsUInt64Number) buffer[i];
            hash *= 1099511628211ULL;
        }
    }

    free(buffer);
    return hash;
}

static cmsBool BatchFileReadable(const char* path)
{
    FILE* f;

    if (path == NULL || path[0] == '\0') return FALSE;
    f = fopen(path, "rb");
    if (f == NULL) return FALSE;
    (void) fclose(f);
    return TRUE;
}

/* Bytes occupied by one packed pixel, including extra (alpha) samples. */
static cmsUInt32Number BatchPixelBytes(cmsUInt32Number format)
{
    return (cmsUInt32Number) T_BYTES(format) *
           ((cmsUInt32Number) T_CHANNELS(format) + (cmsUInt32Number) T_EXTRA(format));
}

/* Colour channels that carry ICC colour data (excludes alpha). */
static cmsUInt32Number BatchColorChannels(cmsUInt32Number format)
{
    return (cmsUInt32Number) T_CHANNELS(format);
}

/* ----------------------------------------------------------------------- */
/* Internal data structures                                                */
/* ----------------------------------------------------------------------- */

typedef struct cmsBatchChain_s {
    cmsUInt64Number srcHash;
    cmsUInt64Number dstHash;
    cmsUInt32Number intent;
    cmsUInt32Number bpc;
    cmsUInt32Number inFormat;
    cmsUInt32Number outFormat;
    cmsUInt32Number wantGamut;

    cmsHTRANSFORM xform;       /* main conversion chain (shared, reentrant) */
    cmsHTRANSFORM probe;       /* gamut-check transform; owns gamutPipe     */
    cmsPipeline* gamutPipe;    /* borrowed from probe                       */
    cmsUInt32Number probeChannels;

    struct cmsBatchChain_s* next;
} cmsBatchChain;

typedef struct cmsBatchRow_s {
    cmsBatchRequest request;
    cmsBatchRecord record;

    cmsHPROFILE srcProfile;
    cmsHPROFILE dstProfile;
    cmsBool srcOwned;
    cmsBool dstOwned;
    cmsBool srcFallback;
    cmsBool prepared;

    cmsUInt32Number effectiveInRowBytes;
    cmsUInt32Number effectiveOutRowBytes;
    cmsUInt32Number outPixelBytes;

    cmsBatchChain* chain;

    cmsUInt32Number bandHeight;
    cmsUInt32Number bandCount;
    cmsUInt32Number* bandOob;
    volatile cmsUInt32Number bandsRemaining;
    double rowStartMs;
} cmsBatchRow;

struct cmsBatchTable_s {
    cmsUInt32Number flags;
    cmsUInt32Number capacity;
    cmsUInt32Number count;
    cmsBatchRow* rows;
    cmsBatchChain* chains;
    cmsContext context;

    char lastError[CMS_BATCH_ERRTEXT_LEN];
    cmsUInt32Number lastErrorCode;
};

typedef struct {
    cmsBatchRow* row;
    cmsUInt32Number band;
} cmsBatchJob;

typedef struct {
    cmsBatchJob* jobs;
    cmsUInt32Number jobCount;
    volatile cmsUInt32Number nextJob;
} cmsBatchPool;

/* ----------------------------------------------------------------------- */
/* Error capture                                                           */
/* ----------------------------------------------------------------------- */

static void BatchLogError(cmsContext context, cmsUInt32Number errorCode, const char* text)
{
    cmsBatchTable* table = (cmsBatchTable*) cmsGetContextUserData(context);

    if (table == NULL) return;
    table->lastErrorCode = errorCode;
    if (text != NULL) {
        strncpy(table->lastError, text, sizeof(table->lastError) - 1);
        table->lastError[sizeof(table->lastError) - 1] = '\0';
    } else {
        table->lastError[0] = '\0';
    }
}

static void BatchClearError(cmsBatchTable* table)
{
    table->lastError[0] = '\0';
    table->lastErrorCode = 0;
}

/* ----------------------------------------------------------------------- */
/* Status strings                                                          */
/* ----------------------------------------------------------------------- */

CMSAPI const char* CMSEXPORT cmsBatchStatusString(cmsBatchStatus status)
{
    switch (status) {
    case CMS_BATCH_OK:                        return "ok";
    case CMS_BATCH_OK_WITH_WARNINGS:          return "ok-with-warnings";
    case CMS_BATCH_ERR_INVALID_ARGUMENT:      return "invalid-argument";
    case CMS_BATCH_ERR_NO_SOURCE_ICC:         return "no-source-icc";
    case CMS_BATCH_ERR_SOURCE_PROFILE:        return "source-profile-invalid";
    case CMS_BATCH_ERR_TARGET_PROFILE:        return "target-profile-invalid";
    case CMS_BATCH_ERR_INTENT:                return "unsupported-intent";
    case CMS_BATCH_ERR_FORMAT:                return "unsupported-raster-format";
    case CMS_BATCH_ERR_VALIDATION:            return "table-validation-failed";
    case CMS_BATCH_ERR_GAMUT_OOB:             return "out-of-gamut";
    case CMS_BATCH_ERR_GAMUT_CHECK:           return "gamut-check-unavailable";
    case CMS_BATCH_ERR_TRANSFORM:             return "transform-failed";
    case CMS_BATCH_ERR_IO:                    return "io-error";
    case CMS_BATCH_ERR_THREAD:                return "thread-pool-error";
    default:                                  return "unknown-status";
    }
}

CMSAPI cmsUInt32Number CMSEXPORT cmsBatchAvailableThreads(void)
{
#if defined(CMS_BATCH_HAVE_PTHREAD) && defined(_SC_NPROCESSORS_ONLN)
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n > 0) return (cmsUInt32Number) n;
#endif
    return 1;
}

/* ----------------------------------------------------------------------- */
/* Table lifecycle                                                         */
/* ----------------------------------------------------------------------- */

CMSAPI cmsBatchTable* CMSEXPORT cmsBatchTableCreate(cmsUInt32Number capacity,
                                                    cmsUInt32Number flags)
{
    cmsBatchTable* table;
    cmsUInt32Number cap = capacity > 0 ? capacity : 16;

    table = (cmsBatchTable*) calloc(1, sizeof(cmsBatchTable));
    if (table == NULL) return NULL;

    table->flags = flags;
    table->capacity = cap;
    table->rows = (cmsBatchRow*) calloc(cap, sizeof(cmsBatchRow));
    if (table->rows == NULL) {
        free(table);
        return NULL;
    }

    table->context = cmsCreateContext(NULL, table);
    if (table->context == NULL) {
        free(table->rows);
        free(table);
        return NULL;
    }
    cmsSetLogErrorHandlerTHR(table->context, BatchLogError);

    return table;
}

static void BatchFreeChain(cmsBatchChain* chain)
{
    if (chain == NULL) return;
    if (chain->xform != NULL) cmsDeleteTransform(chain->xform);
    if (chain->probe != NULL) cmsDeleteTransform(chain->probe);
    /* chain->gamutPipe is owned by chain->probe. */
    free(chain);
}

CMSAPI void CMSEXPORT cmsBatchTableDestroy(cmsBatchTable* table)
{
    cmsUInt32Number i;
    cmsBatchChain* chain;

    if (table == NULL) return;

    for (i = 0; i < table->count; i++) {
        cmsBatchRow* row = &table->rows[i];

        free(row->bandOob);

        if (row->srcOwned && row->srcProfile != NULL)
            cmsCloseProfile(row->srcProfile);
        if (row->dstOwned && row->dstProfile != NULL)
            cmsCloseProfile(row->dstProfile);

        if (row->record.outputOwnedByTable)
            free(row->record.outputPixels);
        if (row->record.maskOwnedByTable)
            free(row->record.gamutMask);
    }

    chain = table->chains;
    while (chain != NULL) {
        cmsBatchChain* next = chain->next;
        BatchFreeChain(chain);
        chain = next;
    }

    if (table->context != NULL)
        cmsDeleteContext(table->context);

    free(table->rows);
    free(table);
}

CMSAPI cmsInt32Number CMSEXPORT cmsBatchTableAdd(cmsBatchTable* table,
                                                const cmsBatchRequest* request)
{
    cmsBatchRow* row;
    cmsBatchRecord* record;

    if (table == NULL || request == NULL) return -1;

    if (table->count == table->capacity) {
        cmsUInt32Number newCapacity = table->capacity * 2;
        cmsBatchRow* grown = (cmsBatchRow*) realloc(table->rows,
                                                     newCapacity * sizeof(cmsBatchRow));
        if (grown == NULL) return -1;
        table->rows = grown;
        table->capacity = newCapacity;
    }

    row = &table->rows[table->count];
    memset(row, 0, sizeof(*row));
    row->request = *request;

    record = &row->record;
    record->index = table->count;
    record->imagePath = request->imagePath;
    record->width = request->width;
    record->height = request->height;
    record->inputFormat = request->inputFormat;
    record->outputFormat = request->outputFormat;
    record->intent = request->intent;
    record->blackPointCompensation = request->blackPointCompensation;
    record->gamutPolicy = request->gamutPolicy;
    record->totalPixels = request->width * request->height;
    record->status = CMS_BATCH_ERR_VALIDATION;
    record->message = "row not validated yet";
    record->_internal = row;

    BatchCopyRef(record->sourceProfileRef, sizeof(record->sourceProfileRef),
                 request->sourceProfilePath);
    BatchCopyRef(record->targetProfileRef, sizeof(record->targetProfileRef),
                 request->targetProfilePath);

    table->count++;
    return (cmsInt32Number) record->index;
}

CMSAPI cmsUInt32Number CMSEXPORT cmsBatchTableCount(const cmsBatchTable* table)
{
    return table != NULL ? table->count : 0;
}

CMSAPI const cmsBatchRecord* CMSEXPORT cmsBatchTableGetRecord(const cmsBatchTable* table,
                                                              cmsUInt32Number index)
{
    if (table == NULL || index >= table->count) return NULL;
    return &table->rows[index].record;
}

/* ----------------------------------------------------------------------- */
/* Profile resolution                                                      */
/* ----------------------------------------------------------------------- */

/* Resolve the source ICC of a row.  Returns TRUE and fills *profile /
 * *owned / *fallback, or FALSE and sets the row result code. */
static cmsBool BatchResolveSource(cmsBatchTable* table, cmsBatchRow* row,
                                  cmsBatchStatus* error)
{
    const cmsBatchRequest* req = &row->request;
    cmsBatchRecord* rec = &row->record;

    if (req->sourceProfile != NULL) {
        row->srcProfile = req->sourceProfile;
        row->srcOwned = FALSE;
        snprintf(rec->sourceProfileRef, sizeof(rec->sourceProfileRef),
                 "handle:%p", (void*) req->sourceProfile);
        return TRUE;
    }

    if (req->sourceProfileMem != NULL && req->sourceProfileMemSize > 0) {
        BatchClearError(table);
        row->srcProfile = cmsOpenProfileFromMemTHR(table->context,
                                                    req->sourceProfileMem,
                                                    req->sourceProfileMemSize);
        if (row->srcProfile == NULL) {
            *error = CMS_BATCH_ERR_SOURCE_PROFILE;
            rec->message = "source ICC memory block is corrupted or not an ICC profile";
            return FALSE;
        }
        row->srcOwned = TRUE;
        snprintf(rec->sourceProfileRef, sizeof(rec->sourceProfileRef),
                 "memory:%u bytes", req->sourceProfileMemSize);
        return TRUE;
    }

    if (req->sourceProfilePath != NULL && req->sourceProfilePath[0] != '\0') {
        if (!BatchFileReadable(req->sourceProfilePath)) {
            *error = CMS_BATCH_ERR_IO;
            rec->message = "source ICC file cannot be opened";
            return FALSE;
        }
        BatchClearError(table);
        row->srcProfile = cmsOpenProfileFromFileTHR(table->context,
                                                    req->sourceProfilePath, "r");
        if (row->srcProfile == NULL) {
            *error = CMS_BATCH_ERR_SOURCE_PROFILE;
            rec->message = "source ICC file is corrupted or not a valid profile";
            return FALSE;
        }
        row->srcOwned = TRUE;
        BatchCopyRef(rec->sourceProfileRef, sizeof(rec->sourceProfileRef),
                     req->sourceProfilePath);
        return TRUE;
    }

    /* No ICC attached to the image: the colour-managed convention is
     * untagged RGB == sRGB.  Strict mode turns this into a hard error. */
    if (table->flags & CMS_BATCH_FLAG_STRICT_NO_SOURCE_ICC) {
        *error = CMS_BATCH_ERR_NO_SOURCE_ICC;
        rec->message = "image carries no ICC profile and strict mode is set";
        return FALSE;
    }

    BatchClearError(table);
    row->srcProfile = cmsCreate_sRGBProfileTHR(table->context);
    if (row->srcProfile == NULL) {
        *error = CMS_BATCH_ERR_SOURCE_PROFILE;
        rec->message = "cannot create built-in sRGB fallback profile";
        return FALSE;
    }
    row->srcOwned = TRUE;
    row->srcFallback = TRUE;
    rec->sourceUsedSrgbFallback = TRUE;
    BatchCopyRef(rec->sourceProfileRef, sizeof(rec->sourceProfileRef),
                 "<none: sRGB fallback>");
    return TRUE;
}

static cmsBool BatchResolveTarget(cmsBatchTable* table, cmsBatchRow* row,
                                  cmsBatchStatus* error)
{
    const cmsBatchRequest* req = &row->request;
    cmsBatchRecord* rec = &row->record;

    if (req->targetProfile != NULL) {
        row->dstProfile = req->targetProfile;
        row->dstOwned = FALSE;
        snprintf(rec->targetProfileRef, sizeof(rec->targetProfileRef),
                 "handle:%p", (void*) req->targetProfile);
        return TRUE;
    }

    if (req->targetProfileMem != NULL && req->targetProfileMemSize > 0) {
        BatchClearError(table);
        row->dstProfile = cmsOpenProfileFromMemTHR(table->context,
                                                    req->targetProfileMem,
                                                    req->targetProfileMemSize);
        if (row->dstProfile == NULL) {
            *error = CMS_BATCH_ERR_TARGET_PROFILE;
            rec->message = "target ICC memory block is corrupted or not an ICC profile";
            return FALSE;
        }
        row->dstOwned = TRUE;
        snprintf(rec->targetProfileRef, sizeof(rec->targetProfileRef),
                 "memory:%u bytes", req->targetProfileMemSize);
        return TRUE;
    }

    if (req->targetProfilePath != NULL && req->targetProfilePath[0] != '\0') {
        if (!BatchFileReadable(req->targetProfilePath)) {
            *error = CMS_BATCH_ERR_IO;
            rec->message = "target ICC file cannot be opened";
            return FALSE;
        }
        BatchClearError(table);
        row->dstProfile = cmsOpenProfileFromFileTHR(table->context,
                                                    req->targetProfilePath, "r");
        if (row->dstProfile == NULL) {
            *error = CMS_BATCH_ERR_TARGET_PROFILE;
            rec->message = "target ICC file is corrupted or not a valid profile";
            return FALSE;
        }
        row->dstOwned = TRUE;
        BatchCopyRef(rec->targetProfileRef, sizeof(rec->targetProfileRef),
                     req->targetProfilePath);
        return TRUE;
    }

    *error = CMS_BATCH_ERR_TARGET_PROFILE;
    rec->message = "target ICC profile is required (path, memory or handle)";
    return FALSE;
}

/* ----------------------------------------------------------------------- */
/* Chain cache                                                             */
/* ----------------------------------------------------------------------- */

static cmsBatchChain* BatchFindChain(cmsBatchTable* table,
                                     cmsUInt64Number srcHash, cmsUInt64Number dstHash,
                                     cmsUInt32Number intent, cmsUInt32Number bpc,
                                     cmsUInt32Number inFormat, cmsUInt32Number outFormat,
                                     cmsUInt32Number wantGamut)
{
    cmsBatchChain* chain;

    for (chain = table->chains; chain != NULL; chain = chain->next) {
        if (chain->srcHash == srcHash && chain->dstHash == dstHash &&
            chain->intent == intent && chain->bpc == bpc &&
            chain->inFormat == inFormat && chain->outFormat == outFormat &&
            chain->wantGamut == wantGamut)
            return chain;
    }
    return NULL;
}

static cmsBatchChain* BatchCreateChain(cmsBatchTable* table, cmsBatchRow* row,
                                       cmsUInt64Number srcHash, cmsUInt64Number dstHash,
                                       cmsBool* gamutFailed)
{
    const cmsBatchRequest* req = &row->request;
    cmsBatchChain* chain;
    cmsUInt32Number dwFlags = req->blackPointCompensation ?
                              cmsFLAGS_BLACKPOINTCOMPENSATION : 0;
    cmsBool bpcArray[2];
    cmsUInt32Number intentArray[2];
    cmsFloat64Number adaptationArray[2];
    cmsHPROFILE profileArray[2];

    if (gamutFailed != NULL) *gamutFailed = FALSE;
    chain = (cmsBatchChain*) calloc(1, sizeof(cmsBatchChain));
    if (chain == NULL) return NULL;

    chain->srcHash = srcHash;
    chain->dstHash = dstHash;
    chain->intent = req->intent;
    chain->bpc = req->blackPointCompensation ? 1u : 0u;
    chain->inFormat = req->inputFormat;
    chain->outFormat = req->outputFormat;
    chain->wantGamut = (req->gamutPolicy != CMS_BATCH_GAMUT_CLIP) ? 1u : 0u;

    /* The main conversion chain.  cmsCreateTransform() applies the BPC flag
     * to both links of the source -> target chain, matching the standard
     * Little CMS usage.  Default optimisation and the one-pixel cache stay
     * enabled. */
    BatchClearError(table);
    chain->xform = cmsCreateTransformTHR(table->context,
                                         row->srcProfile, req->inputFormat,
                                         row->dstProfile, req->outputFormat,
                                         req->intent, dwFlags);
    if (chain->xform == NULL) {
        BatchFreeChain(chain);
        return NULL;
    }

    if (chain->wantGamut) {
        profileArray[0] = row->srcProfile;
        profileArray[1] = row->dstProfile;
        bpcArray[0] = req->blackPointCompensation ? TRUE : FALSE;
        bpcArray[1] = req->blackPointCompensation ? TRUE : FALSE;
        intentArray[0] = req->intent;
        intentArray[1] = req->intent;
        adaptationArray[0] = 1.0;
        adaptationArray[1] = 1.0;

        /* Extended transform with the target as gamut profile at PCS
         * position 1 (the only legal position for a two-profile chain).
         * The transform itself is only used to own the gamut marker
         * pipeline; pixels are probed through that pipeline directly. */
        BatchClearError(table);
        chain->probe = cmsCreateExtendedTransform(table->context,
                                                  2, profileArray,
                                                  bpcArray, intentArray,
                                                  adaptationArray,
                                                  row->dstProfile, 1,
                                                  req->inputFormat, req->outputFormat,
                                                  dwFlags | cmsFLAGS_GAMUTCHECK);
        if (chain->probe == NULL) {
            if (gamutFailed != NULL) *gamutFailed = TRUE;
            BatchFreeChain(chain);
            return NULL;
        }

        chain->gamutPipe = cmsGetTransformGamutCheckPipeline(chain->probe);
        if (chain->gamutPipe == NULL) {
            if (gamutFailed != NULL) *gamutFailed = TRUE;
            BatchFreeChain(chain);
            return NULL;
        }
        chain->probeChannels = cmsPipelineInputChannels(chain->gamutPipe);
    }

    chain->next = table->chains;
    table->chains = chain;
    return chain;
}

/* ----------------------------------------------------------------------- */
/* Per-row validation                                                      */
/* ----------------------------------------------------------------------- */

static cmsBatchStatus BatchValidateRow(cmsBatchTable* table, cmsBatchRow* row)
{
    const cmsBatchRequest* req = &row->request;
    cmsBatchRecord* rec = &row->record;
    double t0 = BatchNowMs();
    cmsBatchStatus error = CMS_BATCH_ERR_INVALID_ARGUMENT;
    cmsInt32Number srcChannels;
    cmsInt32Number dstChannels;
    cmsUInt64Number srcHash;
    cmsUInt64Number dstHash;
    cmsBatchChain* chain;
    cmsBool gamutFailed = FALSE;

    /* Already validated by a previous cmsBatchValidate() call; the chain
     * cache and resolved profiles are still owned by the table. */
    if (rec->validated && row->chain != NULL &&
        row->srcProfile != NULL && row->dstProfile != NULL) {
        rec->validateMs = BatchNowMs() - t0 + rec->validateMs;
        return rec->status;
    }

    rec->validated = FALSE;
    rec->oobPixelCount = 0;

    /* ---- Argument / raster checks ------------------------------------- */

    if (req->pixels == NULL) {
        rec->status = CMS_BATCH_ERR_INVALID_ARGUMENT;
        rec->message = "no input pixel buffer (the batch library works on rasters)";
        goto done;
    }
    if (req->width == 0 || req->height == 0) {
        rec->status = CMS_BATCH_ERR_INVALID_ARGUMENT;
        rec->message = "image width and height must be non-zero";
        goto done;
    }
    if (req->intent > (cmsUInt32Number) INTENT_ABSOLUTE_COLORIMETRIC) {
        rec->status = CMS_BATCH_ERR_INTENT;
        rec->message = "rendering intent must be 0..3 (perceptual/relative/saturation/absolute)";
        goto done;
    }
    if ((cmsUInt32Number) req->gamutPolicy > (cmsUInt32Number) CMS_BATCH_GAMUT_REJECT) {
        rec->status = CMS_BATCH_ERR_INVALID_ARGUMENT;
        rec->message = "unknown out-of-gamut policy";
        goto done;
    }

    if (T_BYTES(req->inputFormat) == 0 || T_BYTES(req->inputFormat) > 2 ||
        T_CHANNELS(req->inputFormat) == 0 || T_CHANNELS(req->inputFormat) > cmsMAXCHANNELS ||
        T_FLOAT(req->inputFormat) || T_PLANAR(req->inputFormat)) {
        rec->status = CMS_BATCH_ERR_FORMAT;
        rec->message = "input format must be packed integer 8/16-bit with 1..16 channels";
        goto done;
    }
    if (T_BYTES(req->outputFormat) == 0 || T_BYTES(req->outputFormat) > 2 ||
        T_CHANNELS(req->outputFormat) == 0 || T_CHANNELS(req->outputFormat) > cmsMAXCHANNELS ||
        T_FLOAT(req->outputFormat) || T_PLANAR(req->outputFormat)) {
        rec->status = CMS_BATCH_ERR_FORMAT;
        rec->message = "output format must be packed integer 8/16-bit with 1..16 channels";
        goto done;
    }

    row->outPixelBytes = BatchPixelBytes(req->outputFormat);
    row->effectiveInRowBytes = req->inputRowBytes != 0 ?
        req->inputRowBytes : req->width * BatchPixelBytes(req->inputFormat);
    row->effectiveOutRowBytes = req->outputRowBytes != 0 ?
        req->outputRowBytes : req->width * row->outPixelBytes;

    if (row->effectiveInRowBytes < (cmsUInt32Number) req->width * BatchPixelBytes(req->inputFormat) ||
        row->effectiveOutRowBytes < (cmsUInt32Number) req->width * row->outPixelBytes) {
        rec->status = CMS_BATCH_ERR_FORMAT;
        rec->message = "row stride is smaller than one packed pixel row";
        goto done;
    }

    /* ---- Profile resolution (this is where missing/corrupt ICC fails) -- */

    if (!BatchResolveSource(table, row, &error)) {
        rec->status = error;
        goto done;
    }
    if (!BatchResolveTarget(table, row, &error)) {
        rec->status = error;
        goto done;
    }

    /* ---- Format / colour-space agreement ------------------------------ */

    srcChannels = cmsChannelsOfColorSpace(cmsGetColorSpace(row->srcProfile));
    dstChannels = cmsChannelsOfColorSpace(cmsGetColorSpace(row->dstProfile));

    if (srcChannels != (cmsInt32Number) BatchColorChannels(req->inputFormat)) {
        rec->status = CMS_BATCH_ERR_FORMAT;
        rec->message = "input raster channel count does not match source ICC colour space";
        goto done;
    }
    if (dstChannels != (cmsInt32Number) BatchColorChannels(req->outputFormat)) {
        rec->status = CMS_BATCH_ERR_FORMAT;
        rec->message = "output raster channel count does not match target ICC colour space";
        goto done;
    }

    /* ---- Build (and cache) the conversion chain ------------------------ */

    srcHash = BatchProfileFingerprint(row->srcProfile);
    dstHash = BatchProfileFingerprint(row->dstProfile);

    chain = BatchFindChain(table, srcHash, dstHash, req->intent,
                           req->blackPointCompensation ? 1u : 0u,
                           req->inputFormat, req->outputFormat,
                           req->gamutPolicy != CMS_BATCH_GAMUT_CLIP ? 1u : 0u);
    if (chain == NULL) {
        chain = BatchCreateChain(table, row, srcHash, dstHash, &gamutFailed);
        if (chain == NULL) {
            if (gamutFailed) {
                rec->status = CMS_BATCH_ERR_GAMUT_CHECK;
                rec->message = "could not build the out-of-gamut probe chain";
            } else {
                rec->status = CMS_BATCH_ERR_TRANSFORM;
                rec->message = "could not link source and target ICC into a transform";
            }
            goto done;
        }
    }
    row->chain = chain;

    /* ---- Row passes validation ----------------------------------------- */

    rec->validated = TRUE;
    rec->status = row->srcFallback ? CMS_BATCH_OK_WITH_WARNINGS : CMS_BATCH_OK;
    rec->message = row->srcFallback ?
        "valid; no source ICC, untagged pixels assumed sRGB" : "valid";
    rec->validateMs = BatchNowMs() - t0;
    return rec->status;

done:
    rec->validated = FALSE;
    if (rec->message == NULL) rec->message = cmsBatchStatusString(rec->status);
    rec->validateMs = BatchNowMs() - t0;

    /* Drop profiles opened by this failed attempt; the table owns nothing
     * else for this row yet (chains are only attached on success). */
    if (row->srcOwned && row->srcProfile != NULL) {
        cmsCloseProfile(row->srcProfile);
        row->srcProfile = NULL;
        row->srcOwned = FALSE;
    }
    if (row->dstOwned && row->dstProfile != NULL) {
        cmsCloseProfile(row->dstProfile);
        row->dstProfile = NULL;
        row->dstOwned = FALSE;
    }
    row->chain = NULL;
    return rec->status;
}

CMSAPI cmsBatchStatus CMSEXPORT cmsBatchValidate(cmsBatchTable* table)
{
    cmsUInt32Number i;
    cmsBatchStatus overall = CMS_BATCH_OK;

    if (table == NULL) return CMS_BATCH_ERR_INVALID_ARGUMENT;

    for (i = 0; i < table->count; i++) {
        cmsBatchStatus st = BatchValidateRow(table, &table->rows[i]);
        if (st >= (cmsBatchStatus) CMS_BATCH_ERR_INVALID_ARGUMENT &&
            overall == CMS_BATCH_OK) {
            overall = CMS_BATCH_ERR_VALIDATION;
        }
    }
    return overall;
}

/* ----------------------------------------------------------------------- */
/* Buffer preparation                                                      */
/* ----------------------------------------------------------------------- */

static cmsBool BatchPrepareBuffers(cmsBatchRow* row)
{
    const cmsBatchRequest* req = &row->request;
    cmsBatchRecord* rec = &row->record;
    size_t outputSize;

    if (req->outputPixels != NULL) {
        rec->outputPixels = req->outputPixels;
        rec->outputOwnedByTable = FALSE;
    } else if (rec->outputPixels == NULL) {
        outputSize = (size_t) row->effectiveOutRowBytes * req->height;
        rec->outputPixels = malloc(outputSize);
        if (rec->outputPixels == NULL) {
            rec->status = CMS_BATCH_ERR_INVALID_ARGUMENT;
            rec->message = "cannot allocate output raster";
            return FALSE;
        }
        rec->outputOwnedByTable = TRUE;
    }

    if (req->gamutPolicy != CMS_BATCH_GAMUT_CLIP) {
        if (req->gamutMask != NULL) {
            rec->gamutMask = req->gamutMask;
            rec->maskOwnedByTable = FALSE;
        } else if (rec->gamutMask == NULL) {
            rec->gamutMask = (cmsUInt8Number*) malloc((size_t) req->width * req->height);
            if (rec->gamutMask == NULL) {
                rec->status = CMS_BATCH_ERR_INVALID_ARGUMENT;
                rec->message = "cannot allocate gamut mask";
                return FALSE;
            }
            rec->maskOwnedByTable = TRUE;
        }
    } else {
        rec->gamutMask = NULL;
    }

    row->bandHeight = CMS_BATCH_BAND_ROWS;
    row->bandCount = (req->height + row->bandHeight - 1) / row->bandHeight;

    free(row->bandOob);
    row->bandOob = (cmsUInt32Number*) calloc(row->bandCount, sizeof(cmsUInt32Number));
    if (row->bandOob == NULL) return FALSE;

    row->prepared = TRUE;
    return TRUE;
}

/* ----------------------------------------------------------------------- */
/* Per-band pixel work                                                     */
/* ----------------------------------------------------------------------- */

static void BatchWriteMarker(const cmsBatchRow* row, cmsUInt8Number* pixel,
                             cmsUInt32Number markerX)
{
    const cmsBatchRequest* req = &row->request;
    cmsUInt32Number outChannels = BatchColorChannels(req->outputFormat);
    cmsUInt32Number bytesPerSample = T_BYTES(req->outputFormat);
    cmsUInt32Number doSwap = T_DOSWAP(req->outputFormat);
    cmsUInt32Number c;
    static const cmsUInt16Number defaultMarker[cmsMAXCHANNELS] =
        { 0xFFFF, 0x0000, 0xFFFF, 0xFFFF, 0, 0, 0, 0,
          0, 0, 0, 0, 0, 0, 0, 0 };

    (void) markerX;

    for (c = 0; c < outChannels && c < cmsMAXCHANNELS; c++) {
        cmsUInt16Number value = req->markerColor != NULL ?
            req->markerColor[c] : defaultMarker[c];
        cmsUInt32Number bufferChannel = doSwap ? (outChannels - 1 - c) : c;

        if (bytesPerSample == 1) {
            pixel[bufferChannel] = (cmsUInt8Number) (value >> 8);
        } else {
            cmsUInt16Number* slot = (cmsUInt16Number*)
                (pixel + (size_t) bufferChannel * bytesPerSample);
            *slot = value;
        }
    }
}

static void BatchProcessJob(cmsBatchJob* job)
{
    cmsBatchRow* row = job->row;
    const cmsBatchRequest* req = &row->request;
    cmsBatchRecord* rec = &row->record;
    cmsBatchChain* chain = row->chain;
    cmsUInt32Number width = req->width;
    cmsUInt32Number top = job->band * row->bandHeight;
    cmsUInt32Number lineCount = req->height - top;
    const cmsUInt8Number* inBase;
    cmsUInt8Number* outBase;
    cmsUInt32Number bandOob = 0;
    cmsUInt32Number y;

    if (lineCount > row->bandHeight) lineCount = row->bandHeight;

    inBase = (const cmsUInt8Number*) req->pixels +
             (size_t) top * row->effectiveInRowBytes;
    outBase = (cmsUInt8Number*) rec->outputPixels +
              (size_t) top * row->effectiveOutRowBytes;

    /* Main conversion of the band.  The shared transform is reentrant:
     * its one-pixel cache is kept on the stack inside cmsDoTransform*. */
    cmsDoTransformLineStride(chain->xform, inBase, outBase,
                              width, lineCount,
                              row->effectiveInRowBytes,
                              row->effectiveOutRowBytes,
                              0, 0);

    if (req->gamutPolicy != CMS_BATCH_GAMUT_CLIP && chain->gamutPipe != NULL) {
        cmsUInt32Number inChannels = BatchColorChannels(req->inputFormat);
        cmsUInt32Number inBytes = T_BYTES(req->inputFormat);
        cmsUInt32Number inExtra = T_EXTRA(req->inputFormat);
        cmsUInt32Number inPixelBytes = inBytes * (inChannels + inExtra);
        cmsUInt32Number doSwap = T_DOSWAP(req->inputFormat);
        cmsUInt32Number reverseFlavor = T_FLAVOR(req->inputFormat);
        cmsUInt32Number outPixelBytes = row->outPixelBytes;
        cmsUInt16Number wIn[cmsMAXCHANNELS];
        cmsUInt16Number wOut[1];

        for (y = 0; y < lineCount; y++) {
            const cmsUInt8Number* inRow = inBase + (size_t) y * row->effectiveInRowBytes;
            cmsUInt8Number* outRow = outBase + (size_t) y * row->effectiveOutRowBytes;
            cmsUInt32Number x;

            for (x = 0; x < width; x++) {
                const cmsUInt8Number* px = inRow + (size_t) x * inPixelBytes;
                cmsUInt32Number c;
                cmsBool oob;

                memset(wIn, 0, sizeof(wIn));
                for (c = 0; c < inChannels && c < cmsMAXCHANNELS; c++) {
                    cmsUInt32Number sourceChannel = doSwap ? (inChannels - 1 - c) : c;
                    cmsUInt16Number v;

                    if (inBytes == 1) {
                        v = (cmsUInt16Number) ((cmsUInt32Number) px[sourceChannel] * 257u);
                    } else {
                        v = ((const cmsUInt16Number*) px)[sourceChannel];
                    }
                    if (reverseFlavor) v = (cmsUInt16Number) (0xFFFFu - v);
                    wIn[c] = v;
                }

                cmsPipelineEval16(wIn, wOut, chain->gamutPipe);
                oob = (wOut[0] >= 1u) ? TRUE : FALSE;

                rec->gamutMask[(size_t)(top + y) * width + x] = oob ? 1u : 0u;
                if (oob) {
                    bandOob++;
                    if (req->gamutPolicy == CMS_BATCH_GAMUT_MARK) {
                        BatchWriteMarker(row,
                                        outRow + (size_t) x * outPixelBytes, x);
                    }
                }
            }
        }
    }

    row->bandOob[job->band] = bandOob;

#if defined(__GNUC__) || defined(__clang__)
    if (__sync_sub_and_fetch(&row->bandsRemaining, 1) == 0) {
        rec->convertMs = BatchNowMs() - row->rowStartMs;
    }
#else
    /* On compilers without __sync builtins the runner is serial, so the
     * per-row counter is only touched from the calling thread. */
    if (row->bandsRemaining > 0) row->bandsRemaining--;
    if (row->bandsRemaining == 0)
        rec->convertMs = BatchNowMs() - row->rowStartMs;
#endif
}

#if defined(CMS_BATCH_HAVE_PTHREAD)
static void* BatchWorkerMain(void* argument)
{
    cmsBatchPool* pool = (cmsBatchPool*) argument;

    for (;;) {
        cmsUInt32Number index = (cmsUInt32Number)
            __sync_fetch_and_add(&pool->nextJob, 1);
        if (index >= pool->jobCount) break;
        BatchProcessJob(&pool->jobs[index]);
    }
    return NULL;
}
#endif

/* ----------------------------------------------------------------------- */
/* Run                                                                     */
/* ----------------------------------------------------------------------- */

static cmsBatchStatus BatchSummarize(cmsBatchTable* table)
{
    cmsUInt32Number i;
    cmsBatchStatus result = CMS_BATCH_OK;

    for (i = 0; i < table->count; i++) {
        cmsBatchRecord* rec = &table->rows[i].record;

        if (!rec->validated) {
            if (result == CMS_BATCH_OK) result = CMS_BATCH_ERR_VALIDATION;
            continue;
        }

        if (rec->status >= (cmsBatchStatus) CMS_BATCH_ERR_INVALID_ARGUMENT) {
            if (result < (cmsBatchStatus) CMS_BATCH_ERR_INVALID_ARGUMENT ||
                result == CMS_BATCH_OK)
                result = rec->status;
        } else if (rec->status == CMS_BATCH_OK_WITH_WARNINGS &&
                   result == CMS_BATCH_OK) {
            result = CMS_BATCH_OK_WITH_WARNINGS;
        }
    }
    return result;
}

CMSAPI cmsBatchStatus CMSEXPORT cmsBatchRun(cmsBatchTable* table,
                                            cmsUInt32Number nThreads)
{
    cmsBatchStatus validationStatus;
    cmsUInt32Number i;
    cmsUInt32Number jobCount = 0;
    cmsBatchJob* jobs = NULL;
    cmsUInt32Number threadCount;
    cmsUInt32Number jobIndex = 0;
    cmsBatchStatus runResult;

    if (table == NULL) return CMS_BATCH_ERR_INVALID_ARGUMENT;

    /* Mandatory pre-conversion validation of the whole table. */
    validationStatus = cmsBatchValidate(table);
    (void) validationStatus;

    /* Prepare storage and count band jobs for every valid row. */
    for (i = 0; i < table->count; i++) {
        cmsBatchRow* row = &table->rows[i];
        if (!row->record.validated) continue;
        if (!BatchPrepareBuffers(row)) {
            row->record.validated = FALSE;
            continue;
        }
        jobCount += row->bandCount;
    }

    if (jobCount == 0) {
        return BatchSummarize(table);
    }

    jobs = (cmsBatchJob*) malloc(jobCount * sizeof(cmsBatchJob));
    if (jobs == NULL) return CMS_BATCH_ERR_INVALID_ARGUMENT;

    for (i = 0; i < table->count; i++) {
        cmsBatchRow* row = &table->rows[i];
        cmsUInt32Number band;
        if (!row->record.validated) continue;

        row->bandsRemaining = row->bandCount;
        row->rowStartMs = BatchNowMs();

        for (band = 0; band < row->bandCount; band++) {
            jobs[jobIndex].row = row;
            jobs[jobIndex].band = band;
            jobIndex++;
        }
    }

    threadCount = nThreads != 0 ? nThreads : cmsBatchAvailableThreads();
    if (table->flags & CMS_BATCH_FLAG_SERIAL) threadCount = 1;
    if (threadCount > CMS_BATCH_MAX_WORKERS) threadCount = CMS_BATCH_MAX_WORKERS;
    if (threadCount > jobCount) threadCount = jobCount;
    if (threadCount < 1) threadCount = 1;

    if (threadCount == 1) {
        cmsUInt32Number j;
        for (j = 0; j < jobCount; j++)
            BatchProcessJob(&jobs[j]);
    } else {
#if defined(CMS_BATCH_HAVE_PTHREAD)
        cmsBatchPool pool;
        pthread_t workers[CMS_BATCH_MAX_WORKERS];
        cmsUInt32Number created = 0;
        cmsUInt32Number w;

        pool.jobs = jobs;
        pool.jobCount = jobCount;
        pool.nextJob = 0;

        for (w = 0; w < threadCount; w++) {
            if (pthread_create(&workers[w], NULL, BatchWorkerMain, &pool) != 0) {
                break;
            }
            created++;
        }

        if (created == 0) {
            /* No worker could be spawned: run the whole queue here. */
            cmsUInt32Number j;
            for (j = 0; j < jobCount; j++)
                BatchProcessJob(&jobs[j]);
        } else {
            for (w = 0; w < created; w++)
                pthread_join(workers[w], NULL);
            /* Workers claim jobs atomically until the queue is exhausted;
             * a partial spawn still completes every job. */
        }
#else
        cmsUInt32Number j;
        for (j = 0; j < jobCount; j++)
            BatchProcessJob(&jobs[j]);
#endif
    }

    free(jobs);

    /* Aggregate per-row gamut counts and apply the policy verdict. */
    for (i = 0; i < table->count; i++) {
        cmsBatchRow* row = &table->rows[i];
        cmsBatchRecord* rec = &row->record;
        cmsUInt32Number b;
        cmsUInt32Number oob = 0;

        if (!rec->validated || !row->prepared) continue;

        for (b = 0; b < row->bandCount; b++)
            oob += row->bandOob[b];
        rec->oobPixelCount = oob;

        switch (rec->gamutPolicy) {
        case CMS_BATCH_GAMUT_REJECT:
            if (oob > 0) {
                rec->status = CMS_BATCH_ERR_GAMUT_OOB;
                rec->message = "out-of-gamut pixels rejected by policy";
            } else if (row->srcFallback) {
                rec->status = CMS_BATCH_OK_WITH_WARNINGS;
                rec->message = "valid; no source ICC, untagged pixels assumed sRGB";
            } else {
                rec->status = CMS_BATCH_OK;
                rec->message = "valid; all pixels inside target gamut";
            }
            break;

        case CMS_BATCH_GAMUT_REPORT:
        case CMS_BATCH_GAMUT_MARK:
            if (oob > 0) {
                rec->status = CMS_BATCH_OK_WITH_WARNINGS;
                rec->message = rec->gamutPolicy == CMS_BATCH_GAMUT_MARK ?
                    "converted; out-of-gamut pixels marked" :
                    "converted; out-of-gamut pixels reported in mask";
            } else if (row->srcFallback) {
                rec->status = CMS_BATCH_OK_WITH_WARNINGS;
                rec->message = "valid; no source ICC, untagged pixels assumed sRGB";
            } else {
                rec->status = CMS_BATCH_OK;
                rec->message = "valid; no out-of-gamut pixels";
            }
            break;

        case CMS_BATCH_GAMUT_CLIP:
        default:
            rec->status = row->srcFallback ? CMS_BATCH_OK_WITH_WARNINGS : CMS_BATCH_OK;
            rec->message = row->srcFallback ?
                "valid; no source ICC, untagged pixels assumed sRGB" : "valid";
            break;
        }
    }

    runResult = BatchSummarize(table);

    /* Keep the table usable: prepared buffers stay attached for re-runs. */
    return runResult;
}

/* ----------------------------------------------------------------------- */
/* One-shot convenience                                                    */
/* ----------------------------------------------------------------------- */

CMSAPI cmsBatchStatus CMSEXPORT cmsBatchConvert(const cmsBatchRequest* request,
                                                cmsBatchRecord* outRecord)
{
    cmsBatchTable* table;
    cmsBatchStatus status;
    const cmsBatchRecord* rowRecord;
    cmsBatchRow* row;

    if (request == NULL || outRecord == NULL) return CMS_BATCH_ERR_INVALID_ARGUMENT;

    memset(outRecord, 0, sizeof(*outRecord));

    table = cmsBatchTableCreate(1, 0);
    if (table == NULL) return CMS_BATCH_ERR_INVALID_ARGUMENT;

    if (cmsBatchTableAdd(table, request) < 0) {
        cmsBatchTableDestroy(table);
        return CMS_BATCH_ERR_INVALID_ARGUMENT;
    }

    status = cmsBatchRun(table, 1);

    rowRecord = cmsBatchTableGetRecord(table, 0);
    if (rowRecord == NULL) {
        cmsBatchTableDestroy(table);
        return CMS_BATCH_ERR_VALIDATION;
    }

    *outRecord = *rowRecord;
    row = (cmsBatchRow*) rowRecord->_internal;

    /* Transfer ownership of table-allocated result storage to the caller
     * record so cmsBatchRecordRelease() can free it after destroy. */
    if (row != NULL) {
        row->record.outputOwnedByTable = FALSE;
        row->record.maskOwnedByTable = FALSE;
        row->record.outputPixels = NULL;
        row->record.gamutMask = NULL;
    }

    cmsBatchTableDestroy(table);
    return status;
}

CMSAPI void CMSEXPORT cmsBatchRecordRelease(cmsBatchRecord* record)
{
    if (record == NULL) return;
    if (record->outputOwnedByTable) free(record->outputPixels);
    if (record->maskOwnedByTable) free(record->gamutMask);
    memset(record, 0, sizeof(*record));
}
