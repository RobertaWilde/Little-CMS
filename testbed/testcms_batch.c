/*
 * testcms_batch.c -- verification for the lcms2_batch ICC conversion table.
 *
 * Covers the acceptance criteria of the batch colour-management chain:
 *   - table structure "image - source ICC - target ICC - intent - result"
 *     with validation before conversion;
 *   - conversion by source/target profiles, rendering intent (including
 *     INTENT_ABSOLUTE_COLORIMETRIC) and black-point compensation;
 *   - out-of-gamut detection and policies (clip/report/mark/reject);
 *   - boundary cases: no ICC, corrupted profile, out-of-gamut colours,
 *     absolute colorimetric intent;
 *   - performance gate: 1000 x 4K conversions within 20 s.
 *
 * Build via the testbed Makefile (check_PROGRAMS = testcms_batch) or
 * manually against liblcms2.  Exit code is the number of failed checks.
 */

#include "lcms2_batch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        printf("  [FAIL] %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
    } \
} while (0)

#define CHECK_EQ(actual, expected, ...) \
    CHECK((actual) == (expected), "%s: expected %lld, got %lld", \
          #actual, (long long)(expected), (long long)(actual))

static double NowMs(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1.0e6;
}

/* Maximum absolute byte difference between two rasters.  Used for paths
 * that round-trip ICC bytes through cmsSaveProfileToMem/open, which may
 * re-encode transfer curves with +/-1 LSB precision. */
static int MaxByteDiff(const unsigned char* a, const unsigned char* b, size_t count)
{
    int maximum = 0;
    for (size_t i = 0; i < count; i++) {
        int difference = abs((int) a[i] - (int) b[i]);
        if (difference > maximum) maximum = difference;
    }
    return maximum;
}

/* ----------------------------------------------------------------------- */
/* Profile / fixture helpers                                               */
/* ----------------------------------------------------------------------- */

static cmsHPROFILE MakeSRGB(void)
{
    return cmsCreate_sRGBProfile();
}

/* Display-P3-ish RGB profile (D65, more saturated primaries than sRGB,
 * gamma 2.2 transfer) -- used to synthesise out-of-gamut colours against
 * the sRGB target. */
static cmsHPROFILE MakeP3(void)
{
    cmsCIExyY white = { 0.3127, 0.3290, 1.0 };
    cmsCIExyYTRIPLE primaries = {
        { 0.6800, 0.3200, 1.0 },   /* red   (P3) */
        { 0.2650, 0.6900, 1.0 },   /* green (P3) */
        { 0.1500, 0.0600, 1.0 }    /* blue  (same as sRGB) */
    };
    cmsToneCurve* gamma = cmsBuildGamma(NULL, 2.2);
    cmsToneCurve* transfer[3];
    cmsHPROFILE profile;

    transfer[0] = gamma;
    transfer[1] = gamma;
    transfer[2] = gamma;
    profile = cmsCreateRGBProfile(&white, &primaries, transfer);
    cmsFreeToneCurve(gamma);
    return profile;
}

static void* ProfileToMem(cmsHPROFILE profile, cmsUInt32Number* sizeOut)
{
    cmsUInt32Number needed = 0;
    void* buffer;

    if (!cmsSaveProfileToMem(profile, NULL, &needed) || needed == 0)
        return NULL;
    buffer = malloc(needed);
    if (buffer == NULL) return NULL;
    if (!cmsSaveProfileToMem(profile, buffer, &needed)) {
        free(buffer);
        return NULL;
    }
    *sizeOut = needed;
    return buffer;
}

/* Locate a shipped testbed ICC fixture regardless of the working directory
 * (make check runs inside testbed/; manual runs usually from the repo root). */
static const char* FindFixture(const char* name, char* path, size_t pathSize)
{
    char candidates[5][256];
    int n = 0;
    const char* env = getenv("CMS_BATCH_TESTDATA");
    FILE* f;

    if (env != NULL) {
        snprintf(candidates[n], sizeof(candidates[0]), "%s/%s", env, name);
        n++;
    }
    snprintf(candidates[n], sizeof(candidates[0]), "%s", name); n++;
    snprintf(candidates[n], sizeof(candidates[0]), "testbed/%s", name); n++;
    snprintf(candidates[n], sizeof(candidates[0]), "../testbed/%s", name); n++;
    snprintf(candidates[n], sizeof(candidates[0]), "../../testbed/%s", name); n++;

    for (int i = 0; i < n; i++) {
        f = fopen(candidates[i], "rb");
        if (f != NULL) {
            fclose(f);
            strncpy(path, candidates[i], pathSize - 1);
            path[pathSize - 1] = '\0';
            return path;
        }
    }
    return NULL;
}

/* Write 'size' bytes to a temp file and return its path. */
static const char* WriteTempBytes(const unsigned char* data, size_t size,
                                 char* path, size_t pathSize)
{
    char template[] = "/tmp/cmsbatch_test_XXXXXX";
    int fd;
    FILE* f;

    fd = mkstemp(template);
    if (fd < 0) return NULL;
    close(fd);
    f = fopen(template, "wb");
    if (f == NULL) return NULL;
    if (size > 0 && fwrite(data, 1, size, f) != size) {
        fclose(f);
        return NULL;
    }
    fclose(f);
    snprintf(path, pathSize, "%s", template);
    return path;
}

static void FillPattern(unsigned char* pixels, cmsUInt32Number width,
                       cmsUInt32Number height)
{
    size_t count = (size_t) width * height * 3;
    for (size_t i = 0; i < count; i++)
        pixels[i] = (unsigned char) ((i * 37u + (i >> 4) * 13u + 11u) & 0xFFu);
}

/* Reference conversion using the stock lcms API with identical parameters. */
static void ReferenceConvert(cmsHPROFILE source, cmsHPROFILE target,
                             const unsigned char* input, unsigned char* output,
                             cmsUInt32Number pixels, cmsUInt32Number intent,
                             cmsBool bpc, cmsUInt32Number format)
{
    cmsUInt32Number flags = bpc ? cmsFLAGS_BLACKPOINTCOMPENSATION : 0;
    cmsHTRANSFORM transform = cmsCreateTransform(source, format, target, format,
                                                 intent, flags);
    if (transform == NULL) {
        printf("  [FATAL] reference transform creation failed\n");
        exit(2);
    }
    cmsDoTransform(transform, input, output, pixels);
    cmsDeleteTransform(transform);
}

/* ----------------------------------------------------------------------- */
/* Test groups                                                             */
/* ----------------------------------------------------------------------- */

static void TestBasicChainAndResultTable(void)
{
    enum { W = 16, H = 16 };
    unsigned char input[W * H * 3];
    unsigned char expected[W * H * 3];
    unsigned char actual[W * H * 3];
    cmsHPROFILE p3 = MakeP3();
    cmsHPROFILE srgb = MakeSRGB();
    cmsBatchTable* table;
    cmsBatchRequest request;
    cmsBatchStatus status;
    const cmsBatchRecord* record;
    int diffs = 0;

    printf("\n== T1 basic chain / table record / byte-exact output ==\n");
    FillPattern(input, W, H);
    ReferenceConvert(p3, srgb, input, expected, W * H,
                     INTENT_RELATIVE_COLORIMETRIC, TRUE, TYPE_RGB_8);

    memset(&request, 0, sizeof(request));
    request.imagePath = "t1-pattern.png";
    request.pixels = input;
    request.width = W;
    request.height = H;
    request.inputFormat = TYPE_RGB_8;
    request.sourceProfile = p3;
    request.targetProfile = srgb;
    request.outputFormat = TYPE_RGB_8;
    request.outputPixels = actual;
    request.intent = INTENT_RELATIVE_COLORIMETRIC;
    request.blackPointCompensation = TRUE;
    request.gamutPolicy = CMS_BATCH_GAMUT_CLIP;

    table = cmsBatchTableCreate(4, 0);
    CHECK(table != NULL, "table creation failed");
    CHECK_EQ(cmsBatchTableAdd(table, &request), 0, "first row index");
    CHECK_EQ(cmsBatchTableCount(table), 1u, "table count after add");

    status = cmsBatchValidate(table);
    CHECK_EQ(status, CMS_BATCH_OK, "validate should pass, got %s",
          cmsBatchStatusString(status));

    status = cmsBatchRun(table, 1);
    CHECK(status == CMS_BATCH_OK || status == CMS_BATCH_OK_WITH_WARNINGS,
          "run status=%s", cmsBatchStatusString(status));

    record = cmsBatchTableGetRecord(table, 0);
    CHECK(record != NULL, "record lookup");
    if (record != NULL) {
        CHECK(record->validated, "row validated flag");
        CHECK_EQ(record->status, CMS_BATCH_OK, "row status");
        CHECK_EQ(record->index, 0u, "record index");
        CHECK_EQ(record->width, W, "width echo");
        CHECK_EQ(record->height, H, "height echo");
        CHECK_EQ(record->intent, (cmsUInt32Number) INTENT_RELATIVE_COLORIMETRIC,
              "intent echo");
        CHECK(record->blackPointCompensation == TRUE, "BPC echo");
        CHECK_EQ(record->gamutPolicy, (cmsUInt32Number) CMS_BATCH_GAMUT_CLIP,
              "gamut policy echo");
        CHECK(strstr(record->sourceProfileRef, "handle:") != NULL,
              "source ref recorded: %s", record->sourceProfileRef);
        CHECK(strstr(record->targetProfileRef, "handle:") != NULL,
              "target ref recorded: %s", record->targetProfileRef);
        CHECK(record->outputPixels == actual, "caller output buffer used");
        CHECK(record->oobPixelCount == 0, "clip policy reports no OOB");
        CHECK(record->convertMs >= 0.0, "timing recorded");

        for (size_t i = 0; i < sizeof(actual); i++)
            if (actual[i] != expected[i]) diffs++;
        CHECK_EQ(diffs, 0, "batch output must match stock lcms transform exactly");
        if (diffs) {
            for (size_t i = 0; i < sizeof(actual) && diffs > 0; i++) {
                if (actual[i] != expected[i]) {
                    printf("    first diff at byte %zu: batch=%u ref=%u\n",
                           i, actual[i], expected[i]);
                    diffs = -1;
                    break;
                }
            }
        }
    }

    cmsBatchTableDestroy(table);
    cmsCloseProfile(p3);
    cmsCloseProfile(srgb);
}

static void TestNoIcc(void)
{
    enum { W = 8, H = 8 };
    unsigned char input[W * H * 3];
    unsigned char expected[W * H * 3];
    unsigned char actual[W * H * 3];
    cmsHPROFILE srgb = MakeSRGB();
    cmsBatchTable* table;
    cmsBatchRequest request;
    cmsBatchStatus status;
    const cmsBatchRecord* record;
    cmsBatchRecord oneShot;
    int diffs = 0;

    printf("\n== T2 no ICC source (untagged RGB -> sRGB fallback) ==\n");
    FillPattern(input, W, H);

    /* Reference: a fresh sRGB source -> the target sRGB handle. */
    {
        cmsHPROFILE fallbackSrgb = MakeSRGB();
        ReferenceConvert(fallbackSrgb, srgb, input, expected, W * H,
                         INTENT_RELATIVE_COLORIMETRIC, FALSE, TYPE_RGB_8);
        cmsCloseProfile(fallbackSrgb);
    }

    memset(&request, 0, sizeof(request));
    request.imagePath = "untagged.png";
    request.pixels = input;
    request.width = W;
    request.height = H;
    request.inputFormat = TYPE_RGB_8;
    /* sourceProfilePath/Mem/Handle all NULL  =>  no ICC */
    request.targetProfile = srgb;
    request.outputFormat = TYPE_RGB_8;
    request.outputPixels = actual;
    request.intent = INTENT_RELATIVE_COLORIMETRIC;
    request.gamutPolicy = CMS_BATCH_GAMUT_CLIP;

    table = cmsBatchTableCreate(2, 0);
    CHECK(cmsBatchTableAdd(table, &request) == 0, "add no-ICC row");
    status = cmsBatchRun(table, 1);
    CHECK(status == CMS_BATCH_OK_WITH_WARNINGS,
          "no-ICC run should be ok-with-warnings, got %s",
          cmsBatchStatusString(status));
    record = cmsBatchTableGetRecord(table, 0);
    CHECK(record != NULL, "record");
    if (record != NULL) {
        CHECK(record->validated, "no-ICC row valid via sRGB fallback");
        CHECK(record->sourceUsedSrgbFallback, "fallback flag set");
        CHECK(strstr(record->sourceProfileRef, "sRGB fallback") != NULL,
              "ref notes fallback: %s", record->sourceProfileRef);
        for (size_t i = 0; i < sizeof(actual); i++)
            if (actual[i] != expected[i]) diffs++;
        CHECK_EQ(diffs, 0, "fallback conversion matches sRGB->target reference");
    }
    cmsBatchTableDestroy(table);

    /* Strict mode: missing source ICC must be a hard validation error. */
    table = cmsBatchTableCreate(2, CMS_BATCH_FLAG_STRICT_NO_SOURCE_ICC);
    CHECK(cmsBatchTableAdd(table, &request) == 0, "add strict row");
    status = cmsBatchValidate(table);
    CHECK_EQ(status, CMS_BATCH_ERR_VALIDATION, "strict validate overall");
    record = cmsBatchTableGetRecord(table, 0);
    if (record != NULL)
        CHECK_EQ(record->status, CMS_BATCH_ERR_NO_SOURCE_ICC,
              "strict row code, got %s", cmsBatchStatusString(record->status));
    status = cmsBatchRun(table, 1);
    CHECK(status >= CMS_BATCH_ERR_INVALID_ARGUMENT, "strict run reports error");
    record = cmsBatchTableGetRecord(table, 0);
    CHECK(record != NULL && record->outputPixels == NULL,
          "rejected row must not produce output");
    cmsBatchTableDestroy(table);

    /* One-shot API with no source ICC and table-owned output. */
    memset(&oneShot, 0, sizeof(oneShot));
    memset(actual, 0xAB, sizeof(actual));
    request.outputPixels = NULL;
    status = cmsBatchConvert(&request, &oneShot);
    CHECK(status == CMS_BATCH_OK_WITH_WARNINGS,
          "one-shot no-ICC status=%s", cmsBatchStatusString(status));
    CHECK(oneShot.outputPixels != NULL, "one-shot owns output");
    CHECK(oneShot.outputOwnedByTable, "ownership flag transferred");
    if (oneShot.outputPixels != NULL) {
        diffs = 0;
        for (unsigned i = 0; i < W * H * 3; i++)
            if (((unsigned char*) oneShot.outputPixels)[i] != expected[i]) diffs++;
        CHECK_EQ(diffs, 0, "one-shot output correct");
    }
    cmsBatchRecordRelease(&oneShot);
    CHECK(oneShot.outputPixels == NULL, "release clears record");

    cmsCloseProfile(srgb);
}

static void TestCorruptedProfiles(void)
{
    cmsHPROFILE srgb = MakeSRGB();
    cmsUInt32Number srgbSize = 0;
    void* srgbBytes = ProfileToMem(srgb, &srgbSize);
    unsigned char garbage[512];
    char corruptPath[256];
    char missingPath[256];
    char fixtureBad[256], fixtureSmall[256], fixtureMpe[256];
    const char* pBad;
    const char* pSmall;
    const char* pMpe;
    const unsigned char goodPixels[4 * 4 * 3] = { 0 };
    cmsBatchTable* table;
    cmsBatchRequest request;
    cmsBatchStatus status;
    const cmsBatchRecord* record;

    printf("\n== T3 corrupted / missing ICC profiles ==\n");

    for (size_t i = 0; i < sizeof(garbage); i++)
        garbage[i] = (unsigned char) ((0x40u + i * 31u) & 0xFFu);

    pBad = FindFixture("bad.icc", fixtureBad, sizeof(fixtureBad));
    pSmall = FindFixture("toosmall.icc", fixtureSmall, sizeof(fixtureSmall));
    pMpe = FindFixture("bad_mpe.icc", fixtureMpe, sizeof(fixtureMpe));
    printf("    fixtures: bad=%s small=%s mpe=%s\n",
           pBad ? pBad : "<missing>", pSmall ? pSmall : "<missing>",
           pMpe ? pMpe : "<missing>");

    /* (a) Garbage source ICC supplied as memory. */
    memset(&request, 0, sizeof(request));
    request.pixels = goodPixels;
    request.width = 4;
    request.height = 4;
    request.inputFormat = TYPE_RGB_8;
    request.sourceProfileMem = garbage;
    request.sourceProfileMemSize = sizeof(garbage);
    request.targetProfileMem = srgbBytes;
    request.targetProfileMemSize = srgbSize;
    request.outputFormat = TYPE_RGB_8;
    request.intent = INTENT_RELATIVE_COLORIMETRIC;

    table = cmsBatchTableCreate(1, 0);
    cmsBatchTableAdd(table, &request);
    status = cmsBatchValidate(table);
    CHECK_EQ(status, CMS_BATCH_ERR_VALIDATION, "garbage mem source validate");
    record = cmsBatchTableGetRecord(table, 0);
    if (record != NULL) {
        CHECK(!record->validated, "garbage row not validated");
        CHECK(record->status == CMS_BATCH_ERR_SOURCE_PROFILE ||
              record->status == CMS_BATCH_ERR_FORMAT ||
              record->status == CMS_BATCH_ERR_TRANSFORM,
              "garbage source rejected with profile/format/transform code, got %s",
              cmsBatchStatusString(record->status));
    }
    status = cmsBatchRun(table, 1);
    CHECK(status >= CMS_BATCH_ERR_INVALID_ARGUMENT, "run refuses bad row");
    record = cmsBatchTableGetRecord(table, 0);
    CHECK(record != NULL && record->outputPixels == NULL, "bad row no output");
    cmsBatchTableDestroy(table);

    /* (b) Shipped corrupted files: bad.icc and toosmall.icc must be rejected. */
    request.sourceProfileMem = NULL;
    request.sourceProfileMemSize = 0;
    request.sourceProfile = NULL;
    if (pBad != NULL) {
        request.sourceProfilePath = pBad;
        table = cmsBatchTableCreate(1, 0);
        cmsBatchTableAdd(table, &request);
        cmsBatchValidate(table);
        record = cmsBatchTableGetRecord(table, 0);
        CHECK(record != NULL && !record->validated, "bad.icc row rejected");
        CHECK(record != NULL && record->status == CMS_BATCH_ERR_SOURCE_PROFILE,
              "bad.icc code=%s", record ? cmsBatchStatusString(record->status) : "<no rec>");
        cmsBatchTableDestroy(table);
    }
    if (pSmall != NULL) {
        request.sourceProfilePath = pSmall;
        table = cmsBatchTableCreate(1, 0);
        cmsBatchTableAdd(table, &request);
        cmsBatchValidate(table);
        record = cmsBatchTableGetRecord(table, 0);
        CHECK(record != NULL && !record->validated, "toosmall.icc row rejected");
        CHECK(record != NULL && record->status == CMS_BATCH_ERR_SOURCE_PROFILE,
              "toosmall.icc code=%s", record ? cmsBatchStatusString(record->status) : "<no rec>");
        cmsBatchTableDestroy(table);
    }
    if (pMpe != NULL) {
        request.sourceProfilePath = pMpe;
        table = cmsBatchTableCreate(1, 0);
        cmsBatchTableAdd(table, &request);
        cmsBatchValidate(table);
        record = cmsBatchTableGetRecord(table, 0);
        CHECK(record != NULL && !record->validated, "bad_mpe.icc row rejected");
    }

    /* (c) Corrupt target file. */
    WriteTempBytes(garbage, sizeof(garbage), corruptPath, sizeof(corruptPath));
    request.sourceProfilePath = NULL;
    request.sourceProfileMem = NULL;
    request.sourceProfileMemSize = 0;
    request.sourceProfile = NULL;
    request.targetProfileMem = NULL;
    request.targetProfileMemSize = 0;
    request.targetProfilePath = corruptPath;
    table = cmsBatchTableCreate(1, 0);
    cmsBatchTableAdd(table, &request);
    cmsBatchValidate(table);
    record = cmsBatchTableGetRecord(table, 0);
    CHECK(record != NULL && !record->validated, "corrupt target rejected");
    CHECK(record != NULL && record->status == CMS_BATCH_ERR_TARGET_PROFILE,
          "corrupt target code=%s", record ? cmsBatchStatusString(record->status) : "<no rec>");
    cmsBatchTableDestroy(table);
    unlink(corruptPath);

    /* (d) Missing profile path -> IO error. */
    snprintf(missingPath, sizeof(missingPath), "/tmp/cmsbatch_does_not_exist_%d.icc",
             (int) getpid());
    request.targetProfilePath = missingPath;
    table = cmsBatchTableCreate(1, 0);
    cmsBatchTableAdd(table, &request);
    cmsBatchValidate(table);
    record = cmsBatchTableGetRecord(table, 0);
    CHECK(record != NULL && record->status == CMS_BATCH_ERR_IO,
          "missing file code=%s", record ? cmsBatchStatusString(record->status) : "<no rec>");
    cmsBatchTableDestroy(table);

    /* (e) Mixed table: good row + corrupted row + good row.  Validation
     *     flags the table; Run converts only the valid rows. */
    {
        unsigned char goodIn[4 * 4 * 3];
        unsigned char goodOut1[4 * 4 * 3];
        unsigned char goodOut2[4 * 4 * 3];
        unsigned char refOut[4 * 4 * 3];
        cmsBatchRequest rows[3];

        FillPattern(goodIn, 4, 4);
        ReferenceConvert(srgb, srgb, goodIn, refOut, 16,
                         INTENT_RELATIVE_COLORIMETRIC, FALSE, TYPE_RGB_8);

        table = cmsBatchTableCreate(3, 0);

        memset(&rows[0], 0, sizeof(rows[0]));
        rows[0].pixels = goodIn; rows[0].width = 4; rows[0].height = 4;
        rows[0].inputFormat = TYPE_RGB_8;
        rows[0].sourceProfile = srgb; rows[0].targetProfile = srgb;
        rows[0].outputFormat = TYPE_RGB_8; rows[0].outputPixels = goodOut1;
        rows[0].intent = INTENT_RELATIVE_COLORIMETRIC;
        cmsBatchTableAdd(table, &rows[0]);

        memset(&rows[1], 0, sizeof(rows[1]));
        rows[1].pixels = goodIn; rows[1].width = 4; rows[1].height = 4;
        rows[1].inputFormat = TYPE_RGB_8;
        rows[1].sourceProfileMem = garbage; rows[1].sourceProfileMemSize = sizeof(garbage);
        rows[1].targetProfile = srgb;
        rows[1].outputFormat = TYPE_RGB_8;
        rows[1].intent = INTENT_RELATIVE_COLORIMETRIC;
        cmsBatchTableAdd(table, &rows[1]);

        memset(&rows[2], 0, sizeof(rows[2]));
        rows[2].pixels = goodIn; rows[2].width = 4; rows[2].height = 4;
        rows[2].inputFormat = TYPE_RGB_8;
        rows[2].sourceProfile = srgb; rows[2].targetProfile = srgb;
        rows[2].outputFormat = TYPE_RGB_8; rows[2].outputPixels = goodOut2;
        rows[2].intent = INTENT_RELATIVE_COLORIMETRIC;
        cmsBatchTableAdd(table, &rows[2]);

        status = cmsBatchValidate(table);
        CHECK_EQ(status, CMS_BATCH_ERR_VALIDATION, "mixed table validation fails");
        CHECK(cmsBatchTableGetRecord(table, 0)->validated, "good row 0 valid");
        CHECK(!cmsBatchTableGetRecord(table, 1)->validated, "bad row 1 invalid");
        CHECK(cmsBatchTableGetRecord(table, 2)->validated, "good row 2 valid");

        status = cmsBatchRun(table, 4);
        CHECK(status >= CMS_BATCH_ERR_INVALID_ARGUMENT, "run reports bad row");
        CHECK(memcmp(goodOut1, refOut, sizeof(refOut)) == 0, "good row 0 converted");
        CHECK(memcmp(goodOut2, refOut, sizeof(refOut)) == 0, "good row 2 converted");
        record = cmsBatchTableGetRecord(table, 1);
        CHECK(record != NULL && !record->validated && record->outputPixels == NULL,
              "bad row skipped during run");

        cmsBatchTableDestroy(table);
    }

    free(srgbBytes);
    cmsCloseProfile(srgb);
}

static void TestOutOfGamut(void)
{
    enum { W = 6, H = 1 };
    /* P3-encoded test colours against an sRGB target. */
    unsigned char input[W * H * 3] = {
        255,   0,   0,   /* 0 P3 red    -> outside sRGB gamut */
          0, 255,   0,   /* 1 P3 green  -> outside sRGB gamut */
          0,   0, 255,   /* 2 P3 blue   -> same primary as sRGB, in gamut */
        128, 128, 128,   /* 3 neutral gray -> in gamut */
        255, 255,   0,   /* 4 P3 yellow -> likely outside */
         10, 200, 255    /* 5 cyan-ish  */
    };
    unsigned char clipOut[W * H * 3];
    unsigned char markOut[W * H * 3];
    unsigned char mask[W * H];
    unsigned char refOut[W * H * 3];
    cmsHPROFILE p3 = MakeP3();
    cmsHPROFILE srgb = MakeSRGB();
    cmsUInt32Number p3Size = 0, srgbSize = 0;
    void* p3Bytes = ProfileToMem(p3, &p3Size);
    void* srgbBytes = ProfileToMem(srgb, &srgbSize);
    cmsBatchTable* table;
    cmsBatchRequest request;
    cmsBatchStatus status;
    const cmsBatchRecord* record;

    printf("\n== T4 out-of-gamut detection and policies ==\n");

    ReferenceConvert(p3, srgb, input, refOut, W * H,
                     INTENT_RELATIVE_COLORIMETRIC, TRUE, TYPE_RGB_8);

    /* REPORT policy: mask + count, output equals normal conversion. */
    memset(&request, 0, sizeof(request));
    request.pixels = input;
    request.width = W;
    request.height = H;
    request.inputFormat = TYPE_RGB_8;
    request.sourceProfileMem = p3Bytes;
    request.sourceProfileMemSize = p3Size;
    request.targetProfileMem = srgbBytes;
    request.targetProfileMemSize = srgbSize;
    request.outputFormat = TYPE_RGB_8;
    request.outputPixels = clipOut;
    request.gamutMask = mask;
    request.intent = INTENT_RELATIVE_COLORIMETRIC;
    request.blackPointCompensation = TRUE;
    request.gamutPolicy = CMS_BATCH_GAMUT_REPORT;

    table = cmsBatchTableCreate(1, 0);
    cmsBatchTableAdd(table, &request);
    status = cmsBatchRun(table, 1);
    CHECK(status == CMS_BATCH_OK_WITH_WARNINGS, "report run status=%s",
          cmsBatchStatusString(status));
    record = cmsBatchTableGetRecord(table, 0);
    CHECK(record != NULL, "record");
    if (record != NULL) {
        printf("    oob count=%u mask=[%u,%u,%u,%u,%u,%u]\n",
               record->oobPixelCount, mask[0], mask[1], mask[2],
               mask[3], mask[4], mask[5]);
        CHECK(record->oobPixelCount >= 2, "at least P3 red/green are OOB, got %u",
              record->oobPixelCount);
        CHECK(mask[0] == 1, "P3 red flagged OOB");
        CHECK(mask[1] == 1, "P3 green flagged OOB");
        CHECK(mask[3] == 0, "neutral gray is in gamut");
        CHECK(record->gamutMask == mask, "caller mask used");
        CHECK(MaxByteDiff(clipOut, refOut, sizeof(refOut)) <= 1,
              "report output matches normal conversion (max LSB diff <= 1, got %d)",
              MaxByteDiff(clipOut, refOut, sizeof(refOut)));
    }
    cmsBatchTableDestroy(table);

    /* REJECT policy: row fails with CMS_BATCH_ERR_GAMUT_OOB but output exists. */
    request.gamutPolicy = CMS_BATCH_GAMUT_REJECT;
    request.gamutMask = NULL;
    request.outputPixels = clipOut;
    table = cmsBatchTableCreate(1, 0);
    cmsBatchTableAdd(table, &request);
    status = cmsBatchRun(table, 1);
    CHECK_EQ(status, CMS_BATCH_ERR_GAMUT_OOB, "reject overall status");
    record = cmsBatchTableGetRecord(table, 0);
    if (record != NULL) {
        CHECK_EQ(record->status, CMS_BATCH_ERR_GAMUT_OOB, "row status OOB");
        CHECK(record->oobPixelCount >= 2, "count retained");
        CHECK(record->outputPixels != NULL, "output still produced");
        CHECK(record->maskOwnedByTable && record->gamutMask != NULL,
              "table owns mask for reject row");
        if (record->gamutMask != NULL)
            CHECK(record->gamutMask[0] == 1, "table mask flags red");
    }
    cmsBatchTableDestroy(table);

    /* MARK policy: OOB pixels become the magenta marker in the output. */
    memset(markOut, 0, sizeof(markOut));
    request.gamutPolicy = CMS_BATCH_GAMUT_MARK;
    request.gamutMask = mask;
    request.outputPixels = markOut;
    table = cmsBatchTableCreate(1, 0);
    cmsBatchTableAdd(table, &request);
    cmsBatchRun(table, 1);
    record = cmsBatchTableGetRecord(table, 0);
    if (record != NULL) {
        printf("    marked red pixel RGB=(%u,%u,%u) expected (255,0,255)\n",
               markOut[0], markOut[1], markOut[2]);
        CHECK(markOut[0] == 255 && markOut[1] == 0 && markOut[2] == 255,
              "OOB red replaced by magenta marker");
        /* The in-gamut gray pixel keeps its converted value. */
        CHECK(memcmp(&markOut[3 * 3], &refOut[3 * 3], 3) == 0,
              "in-gamut gray not marked");
    }
    cmsBatchTableDestroy(table);

    /* CLIP policy: no mask analysis, output byte-exact vs reference. */
    request.gamutPolicy = CMS_BATCH_GAMUT_CLIP;
    request.gamutMask = NULL;
    request.outputPixels = clipOut;
    table = cmsBatchTableCreate(1, 0);
    cmsBatchTableAdd(table, &request);
    cmsBatchRun(table, 1);
    record = cmsBatchTableGetRecord(table, 0);
    if (record != NULL) {
        CHECK_EQ(record->oobPixelCount, 0u, "clip counts no OOB");
        CHECK(record->gamutMask == NULL, "clip has no mask");
        CHECK(MaxByteDiff(clipOut, refOut, sizeof(refOut)) <= 1,
              "clip output matches reference (max LSB diff <= 1, got %d)",
              MaxByteDiff(clipOut, refOut, sizeof(refOut)));
    }
    cmsBatchTableDestroy(table);

    free(p3Bytes);
    free(srgbBytes);
    cmsCloseProfile(p3);
    cmsCloseProfile(srgb);
}

static void TestIntentsIncludingAbsolute(void)
{
    enum { W = 24, H = 12 };
    unsigned char input[W * H * 3];
    unsigned char actual[W * H * 3];
    unsigned char expected[W * H * 3];
    cmsHPROFILE p3 = MakeP3();
    cmsHPROFILE srgb = MakeSRGB();
    static const cmsUInt32Number intents[4] = {
        INTENT_PERCEPTUAL, INTENT_RELATIVE_COLORIMETRIC,
        INTENT_SATURATION, INTENT_ABSOLUTE_COLORIMETRIC
    };
    const char* names[4] = {
        "perceptual", "relative-colorimetric", "saturation",
        "absolute-colorimetric"
    };

    printf("\n== T5 rendering intents (absolute colorimetric included) ==\n");
    FillPattern(input, W, H);

    for (int k = 0; k < 4; k++) {
        cmsBatchTable* table;
        cmsBatchRequest request;
        cmsBatchStatus status;
        const cmsBatchRecord* record;
        int diffs = 0;
        cmsBool bpc = (k == 3) ? TRUE : FALSE;  /* absolute case exercises BPC too */

        ReferenceConvert(p3, srgb, input, expected, W * H, intents[k], bpc, TYPE_RGB_8);

        memset(&request, 0, sizeof(request));
        request.pixels = input;
        request.width = W;
        request.height = H;
        request.inputFormat = TYPE_RGB_8;
        request.sourceProfile = p3;
        request.targetProfile = srgb;
        request.outputFormat = TYPE_RGB_8;
        request.outputPixels = actual;
        request.intent = intents[k];
        request.blackPointCompensation = bpc;
        request.gamutPolicy = CMS_BATCH_GAMUT_CLIP;

        table = cmsBatchTableCreate(1, 0);
        cmsBatchTableAdd(table, &request);
        status = cmsBatchRun(table, 1);
        record = cmsBatchTableGetRecord(table, 0);
        CHECK(status == CMS_BATCH_OK, "intent %s run status=%s",
              names[k], cmsBatchStatusString(status));
        if (record != NULL) {
            CHECK_EQ(record->intent, intents[k], "intent %s echoed", names[k]);
            CHECK(record->validated, "intent %s validated", names[k]);
            for (size_t i = 0; i < sizeof(actual); i++)
                if (actual[i] != expected[i]) diffs++;
            CHECK_EQ(diffs, 0, "intent %s output matches stock transform", names[k]);
        }
        cmsBatchTableDestroy(table);
        printf("    intent %-22s ok (byte-exact vs reference)\n", names[k]);
    }

    /* Illegal intent must be rejected at validation. */
    {
        cmsBatchTable* table;
        cmsBatchRequest request;
        cmsBatchStatus status;

        memset(&request, 0, sizeof(request));
        request.pixels = input;
        request.width = W;
        request.height = H;
        request.inputFormat = TYPE_RGB_8;
        request.sourceProfile = p3;
        request.targetProfile = srgb;
        request.outputFormat = TYPE_RGB_8;
        request.intent = 99;

        table = cmsBatchTableCreate(1, 0);
        cmsBatchTableAdd(table, &request);
        status = cmsBatchValidate(table);
        CHECK_EQ(status, CMS_BATCH_ERR_VALIDATION, "illegal intent fails table");
        CHECK_EQ(cmsBatchTableGetRecord(table, 0)->status, CMS_BATCH_ERR_INTENT,
              "illegal intent code");
        cmsBatchTableDestroy(table);
    }

    cmsCloseProfile(p3);
    cmsCloseProfile(srgb);
}

static void TestThousandRowTableStructure(void)
{
    enum { ROWS = 1000, W = 8, H = 8 };
    static unsigned char input[W * H * 3];
    cmsHPROFILE p3 = MakeP3();
    cmsHPROFILE srgb = MakeSRGB();
    cmsBatchTable* table = cmsBatchTableCreate(ROWS, 0);
    cmsBatchRequest request;
    cmsBatchStatus status;
    int i;

    printf("\n== T6 1000-row table structure / parallel dispatch ==\n");
    FillPattern(input, W, H);
    CHECK(table != NULL, "table");

    memset(&request, 0, sizeof(request));
    request.pixels = input;
    request.width = W;
    request.height = H;
    request.inputFormat = TYPE_RGB_8;
    request.sourceProfile = p3;
    request.targetProfile = srgb;
    request.outputFormat = TYPE_RGB_8;
    request.intent = INTENT_RELATIVE_COLORIMETRIC;
    request.blackPointCompensation = TRUE;
    request.gamutPolicy = CMS_BATCH_GAMUT_CLIP;

    for (i = 0; i < ROWS; i++) {
        request.imagePath = NULL;
        CHECK(cmsBatchTableAdd(table, &request) == i, "add row %d", i);
    }
    CHECK_EQ(cmsBatchTableCount(table), (cmsUInt32Number) ROWS, "row count");

    status = cmsBatchRun(table, 0);
    CHECK(status == CMS_BATCH_OK, "1000-row run status=%s",
          cmsBatchStatusString(status));
    for (i = 0; i < ROWS; i++) {
        const cmsBatchRecord* record = cmsBatchTableGetRecord(table, i);
        if (!record || !record->validated || record->status != CMS_BATCH_OK ||
            record->outputPixels == NULL) {
            CHECK(0, "row %d bad (rec=%p)", i, (void*) record);
            break;
        }
    }
    CHECK(i == ROWS, "all 1000 rows converted");

    cmsBatchTableDestroy(table);
    cmsCloseProfile(p3);
    cmsCloseProfile(srgb);
}

static int TestPerformanceGate(void)
{
    enum { IMAGES = 1000, W = 3840, H = 2160 };
    cmsUInt32Number pixels = W * H;
    unsigned char* input;
    unsigned char* output;
    cmsHPROFILE p3 = MakeP3();
    cmsHPROFILE srgb = MakeSRGB();
    cmsUInt32Number p3Size = 0, srgbSize = 0;
    void* p3Bytes = ProfileToMem(p3, &p3Size);
    void* srgbBytes = ProfileToMem(srgb, &srgbSize);
    cmsBatchTable* table;
    cmsBatchRequest request;
    double t0, elapsed;
    int limitMs = 20000;
    const char* limitEnv = getenv("CMS_BATCH_PERF_LIMIT_MS");
    int failed = 0;

    printf("\n== T7 performance gate: %d x 4K (3840x2160) <= 20 s ==\n", IMAGES);

    if (getenv("CMS_BATCH_SKIP_PERF") != NULL) {
        printf("    skipped (CMS_BATCH_SKIP_PERF set)\n");
        free(p3Bytes); free(srgbBytes);
        cmsCloseProfile(p3); cmsCloseProfile(srgb);
        return 0;
    }
    if (limitEnv != NULL) limitMs = atoi(limitEnv);

    input = (unsigned char*) malloc((size_t) pixels * 3);
    output = (unsigned char*) malloc((size_t) pixels * 3);
    if (input == NULL || output == NULL) {
        printf("  [FATAL] cannot allocate 4K buffers\n");
        return 2;
    }
    FillPattern(input, W, H);

    table = cmsBatchTableCreate(1, 0);
    memset(&request, 0, sizeof(request));
    request.pixels = input;
    request.width = W;
    request.height = H;
    request.inputFormat = TYPE_RGB_8;
    request.sourceProfileMem = p3Bytes;
    request.sourceProfileMemSize = p3Size;
    request.targetProfileMem = srgbBytes;
    request.targetProfileMemSize = srgbSize;
    request.outputFormat = TYPE_RGB_8;
    request.outputPixels = output;
    request.intent = INTENT_RELATIVE_COLORIMETRIC;
    request.blackPointCompensation = TRUE;
    request.gamutPolicy = CMS_BATCH_GAMUT_CLIP;
    cmsBatchTableAdd(table, &request);

    /* Warm-up: validates and builds the shared chain, primes threads. */
    cmsBatchRun(table, 0);

    t0 = NowMs();
    for (int i = 0; i < IMAGES; i++) {
        cmsBatchStatus st = cmsBatchRun(table, 0);
        if (st != CMS_BATCH_OK && st != CMS_BATCH_OK_WITH_WARNINGS) {
            printf("  [FAIL] perf iteration %d status=%s\n", i,
                   cmsBatchStatusString(st));
            failed = 1;
            break;
        }
    }
    elapsed = NowMs() - t0;

    printf("    %d x 4K RGB8 conversions in %.1f ms "
           "(%.2f ms/image, %.0f MPix/s aggregate, %u threads auto)\n",
           IMAGES, elapsed, elapsed / IMAGES,
           (double) IMAGES * pixels / 1.0e6 / (elapsed / 1000.0),
           cmsBatchAvailableThreads());
    printf("    gate limit %d ms: %s\n", limitMs,
           elapsed <= (double) limitMs ? "PASS" : "FAIL");
    if (elapsed > (double) limitMs) failed = 1;

    /* Sanity: output actually changed / is non-trivial. */
    {
        unsigned long long sum = 0;
        for (size_t i = 0; i < (size_t) pixels * 3; i += 997) sum += output[i];
        CHECK(sum != 0, "perf output produced");
    }

    cmsBatchTableDestroy(table);
    free(input);
    free(output);
    free(p3Bytes);
    free(srgbBytes);
    cmsCloseProfile(p3);
    cmsCloseProfile(srgb);
    return failed;
}

int main(int argc, char** argv)
{
    int runPerf = 1;
    int perfFailed;

    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "--quick") == 0) runPerf = 0;

    printf("Little CMS batch table test (lcms2_batch API version %d)\n",
           CMS_BATCH_API_VERSION);
    printf("available worker threads: %u\n", cmsBatchAvailableThreads());

    TestBasicChainAndResultTable();
    TestNoIcc();
    TestCorruptedProfiles();
    TestOutOfGamut();
    TestIntentsIncludingAbsolute();
    TestThousandRowTableStructure();

    perfFailed = 0;
    if (runPerf) perfFailed = TestPerformanceGate();
    else printf("\n== T7 performance gate skipped (--quick) ==\n");

    printf("\n========================================\n");
    printf("checks=%d failures=%d perf=%s\n", g_checks, g_failures,
           perfFailed ? "FAIL" : "PASS");
    printf("========================================\n");

    return (g_failures != 0 || perfFailed != 0) ? 1 : 0;
}
