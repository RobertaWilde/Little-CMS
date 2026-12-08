/*
 * cmsbatch -- manifest driven ICC conversion table front-end.
 *
 * Reads a CSV manifest whose rows are the
 *   image, source ICC, target ICC, intent, BPC, gamut policy, output
 * table consumed by the lcms2_batch API, validates the whole table before
 * converting and writes a CSV report with the per-row conversion result.
 *
 * Supported raster assets: binary PPM (P6, RGB8) and raw packed RGB8
 * (".raw"/".rgb", dimensions from the width/height columns or --width).
 *
 * `cmsbatch bench` runs the 1000 x 4K performance gate without any file
 * assets (bounded memory, chain reused across all iterations).
 */

#include "lcms2_batch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>

static double NowMs(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1.0e6;
}

static char* Trim(char* s)
{
    char* end;
    while (*s && isspace((unsigned char) *s)) s++;
    end = s + strlen(s);
    while (end > s && isspace((unsigned char) end[-1])) *--end = '\0';
    return s;
}

static void CopyStr(char* dst, size_t dstSize, const char* src)
{
    if (dstSize == 0) return;
    if (src == NULL) { dst[0] = '\0'; return; }
    strncpy(dst, src, dstSize - 1);
    dst[dstSize - 1] = '\0';
}

static const char* GamutName(cmsBatchGamutPolicy policy)
{
    switch (policy) {
    case CMS_BATCH_GAMUT_REPORT: return "report";
    case CMS_BATCH_GAMUT_MARK: return "mark";
    case CMS_BATCH_GAMUT_REJECT: return "reject";
    case CMS_BATCH_GAMUT_CLIP:
    default: return "clip";
    }
}

static cmsUInt32Number ParseIntent(const char* text, int* ok)
{
    if (strcmp(text, "perceptual") == 0) return INTENT_PERCEPTUAL;
    if (strcmp(text, "relative") == 0 || strcmp(text, "relative-colorimetric") == 0)
        return INTENT_RELATIVE_COLORIMETRIC;
    if (strcmp(text, "saturation") == 0) return INTENT_SATURATION;
    if (strcmp(text, "absolute") == 0 ||
        strcmp(text, "absolute-colorimetric") == 0)
        return INTENT_ABSOLUTE_COLORIMETRIC;
    if (text[0] >= '0' && text[0] <= '9') {
        int value = atoi(text);
        if (value >= 0 && value <= 3) return (cmsUInt32Number) value;
    }
    *ok = 0;
    return INTENT_RELATIVE_COLORIMETRIC;
}

static cmsBatchGamutPolicy ParseGamut(const char* text, int* ok)
{
    if (strcmp(text, "clip") == 0) return CMS_BATCH_GAMUT_CLIP;
    if (strcmp(text, "report") == 0) return CMS_BATCH_GAMUT_REPORT;
    if (strcmp(text, "mark") == 0) return CMS_BATCH_GAMUT_MARK;
    if (strcmp(text, "reject") == 0) return CMS_BATCH_GAMUT_REJECT;
    *ok = 0;
    return CMS_BATCH_GAMUT_CLIP;
}

static cmsBool ParseBool(const char* text)
{
    return strcmp(text, "1") == 0 || strcmp(text, "true") == 0 ||
           strcmp(text, "yes") == 0 || strcmp(text, "on") == 0;
}

/* Split a CSV line into at most 'maxFields' NUL terminated fields. */
static int SplitCsv(char* line, char** fields, int maxFields)
{
    int count = 0;
    char* p = line;

    fields[count++] = Trim(p);
    while (*p != '\0' && count < maxFields) {
        if (*p == ',') {
            *p = '\0';
            fields[count++] = Trim(p + 1);
        }
        p++;
    }
    return count;
}

/* ----------------------------------------------------------------------- */
/* Minimal PPM (P6 RGB8) / raw RGB8 IO                                      */
/* ----------------------------------------------------------------------- */

static unsigned char* LoadPpm(const char* path, cmsUInt32Number* width,
                             cmsUInt32Number* height)
{
    FILE* f = fopen(path, "rb");
    char magic[3] = { 0, 0, 0 };
    int c;
    int values[3] = { 0, 0, 0 };
    int valueIndex = 0;
    unsigned char* pixels;
    size_t bytes;

    if (f == NULL) return NULL;
    if (fread(magic, 1, 2, f) != 2 || magic[0] != 'P' || magic[1] != '6') {
        fclose(f);
        return NULL;
    }

    /* Parse width, height, maxval, skipping whitespace and '#' comments. */
    while (valueIndex < 3) {
        c = fgetc(f);
        if (c == '#') {
            while (c != '\n' && c != EOF) c = fgetc(f);
            continue;
        }
        if (isspace(c)) continue;
        if (c == EOF) break;
        ungetc(c, f);
        if (fscanf(f, "%d", &values[valueIndex++]) != 1) break;
    }
    /* Single whitespace after maxval precedes the binary payload. */
    c = fgetc(f);
    (void) c;

    if (values[0] <= 0 || values[1] <= 0 || values[2] != 255) {
        fclose(f);
        return NULL;
    }

    *width = (cmsUInt32Number) values[0];
    *height = (cmsUInt32Number) values[1];
    bytes = (size_t) *width * *height * 3;
    pixels = (unsigned char*) malloc(bytes);
    if (pixels == NULL) { fclose(f); return NULL; }
    if (fread(pixels, 1, bytes, f) != bytes) {
        free(pixels);
        fclose(f);
        return NULL;
    }
    fclose(f);
    return pixels;
}

static unsigned char* LoadRaw(const char* path, cmsUInt32Number width,
                             cmsUInt32Number height)
{
    FILE* f = fopen(path, "rb");
    unsigned char* pixels;
    size_t bytes;
    if (f == NULL || width == 0 || height == 0) return NULL;
    bytes = (size_t) width * height * 3;
    pixels = (unsigned char*) malloc(bytes);
    if (pixels == NULL) { if (f) fclose(f); return NULL; }
    if (fread(pixels, 1, bytes, f) != bytes) {
        free(pixels);
        fclose(f);
        return NULL;
    }
    fclose(f);
    return pixels;
}

static cmsBool WritePpm(const char* path, const unsigned char* pixels,
                        cmsUInt32Number width, cmsUInt32Number height)
{
    FILE* f = fopen(path, "wb");
    if (f == NULL) return FALSE;
    if (fprintf(f, "P6\n%u %u\n255\n", width, height) < 0 ||
        fwrite(pixels, 1, (size_t) width * height * 3, f) !=
            (size_t) width * height * 3) {
        fclose(f);
        return FALSE;
    }
    if (fclose(f) != 0) return FALSE;
    return TRUE;
}

static cmsBool WriteRaw(const char* path, const unsigned char* pixels,
                       cmsUInt32Number width, cmsUInt32Number height)
{
    FILE* f = fopen(path, "wb");
    size_t bytes = (size_t) width * height * 3;
    if (f == NULL) return FALSE;
    if (fwrite(pixels, 1, bytes, f) != bytes) { fclose(f); return FALSE; }
    return fclose(f) == 0;
}

static cmsBool HasExtension(const char* path, const char* ext)
{
    size_t pathLen = strlen(path);
    size_t extLen = strlen(ext);
    if (pathLen < extLen) return FALSE;
    return cmsstrcasecmp(path + pathLen - extLen, ext) == 0;
}

/* ----------------------------------------------------------------------- */
/* Manifest row                                                            */
/* ----------------------------------------------------------------------- */

typedef struct {
    char image[512];
    char sourceIcc[512];
    char targetIcc[512];
    char output[512];
    cmsUInt32Number intent;
    cmsBool bpc;
    cmsBatchGamutPolicy gamut;
    cmsUInt32Number width;
    cmsUInt32Number height;
    cmsBool intentOk;
    cmsBool gamutOk;
    unsigned char* pixels;
} ManifestRow;

static int LoadManifest(const char* manifestPath, ManifestRow** rowsOut,
                       int* countOut)
{
    FILE* f = fopen(manifestPath, "r");
    char line[4096];
    ManifestRow* rows = NULL;
    int count = 0;
    int capacity = 0;
    int lineNo = 0;

    if (f == NULL) {
        fprintf(stderr, "cmsbatch: cannot open manifest '%s'\n", manifestPath);
        return -1;
    }

    while (fgets(line, sizeof(line), f) != NULL) {
        char* fields[16];
        int n;
        ManifestRow* row;
        char* newline = strchr(line, '\n');
        if (newline) *newline = '\0';
        lineNo++;

        if (Trim(line)[0] == '\0' || line[0] == '#') continue;

        n = SplitCsv(line, fields, 16);

        /* Optional header. */
        if (lineNo == 1 && n >= 1 && strcmp(fields[0], "image") == 0)
            continue;

        if (count == capacity) {
            capacity = capacity ? capacity * 2 : 16;
            ManifestRow* grown = (ManifestRow*) realloc(rows,
                                                         (size_t) capacity * sizeof(*rows));
            if (grown == NULL) { free(rows); fclose(f); return -1; }
            rows = grown;
        }
        row = &rows[count++];
        memset(row, 0, sizeof(*row));
        row->intent = INTENT_RELATIVE_COLORIMETRIC;
        row->gamut = CMS_BATCH_GAMUT_CLIP;
        row->intentOk = TRUE;
        row->gamutOk = TRUE;

        CopyStr(row->image, sizeof(row->image), n > 0 ? fields[0] : "");
        if (n > 1) CopyStr(row->sourceIcc, sizeof(row->sourceIcc), fields[1]);
        if (n > 2) CopyStr(row->targetIcc, sizeof(row->targetIcc), fields[2]);
        if (n > 3 && fields[3][0])
            row->intent = ParseIntent(fields[3], &row->intentOk);
        if (n > 4 && fields[4][0])
            row->bpc = ParseBool(fields[4]);
        if (n > 5 && fields[5][0])
            row->gamut = ParseGamut(fields[5], &row->gamutOk);
        if (n > 6 && fields[6][0])
            CopyStr(row->output, sizeof(row->output), fields[6]);
        if (n > 7 && fields[7][0]) row->width = (cmsUInt32Number) atoi(fields[7]);
        if (n > 8 && fields[8][0]) row->height = (cmsUInt32Number) atoi(fields[8]);
    }
    fclose(f);
    *rowsOut = rows;
    *countOut = count;
    return 0;
}

/* ----------------------------------------------------------------------- */
/* Report                                                                  */
/* ----------------------------------------------------------------------- */

static FILE* g_report = NULL;

static void WriteReportHeader(void)
{
    if (g_report == NULL) return;
    fprintf(g_report,
            "index,image,source_icc,target_icc,intent,bpc,gamut,"
            "status,status_code,oob_pixels,total_pixels,convert_ms,message\n");
}

static void WriteReportRow(cmsUInt32Number index, const ManifestRow* row,
                          const cmsBatchRecord* record)
{
    char safeMessage[256];
    const char* message = record->message ? record->message : "";
    size_t i;
    if (g_report == NULL) return;
    for (i = 0; message[i] && i < sizeof(safeMessage) - 1; i++)
        safeMessage[i] = (message[i] == ',' || message[i] == '\n') ? ';' : message[i];
    safeMessage[i] = '\0';
    fprintf(g_report, "%u,%s,%s,%s,%u,%d,%s,%s,%d,%u,%u,%.3f,%s\n",
            index,
            row->image[0] ? row->image : "-",
            row->sourceIcc[0] ? row->sourceIcc : "<none>",
            row->targetIcc[0] ? row->targetIcc : "-",
            record->intent, record->blackPointCompensation ? 1 : 0,
            GamutName(record->gamutPolicy),
            cmsBatchStatusString(record->status),
            (int) record->status,
            record->oobPixelCount, record->totalPixels,
            record->convertMs, safeMessage);
}

/* ----------------------------------------------------------------------- */
/* Manifest run                                                            */
/* ----------------------------------------------------------------------- */

static int RunManifest(const char* manifestPath, const char* reportPath,
                       cmsUInt32Number threads, int chunkSize)
{
    ManifestRow* rows = NULL;
    int count = 0;
    int exitCode = 0;
    cmsUInt32Number totalOk = 0, totalWarn = 0, totalError = 0;
    cmsUInt32Number totalOob = 0;
    double tStart = NowMs();
    int start = 0;

    if (LoadManifest(manifestPath, &rows, &count) != 0) return 2;
    if (count == 0) {
        fprintf(stderr, "cmsbatch: manifest contains no rows\n");
        free(rows);
        return 2;
    }

    if (reportPath != NULL) {
        g_report = fopen(reportPath, "w");
        if (g_report == NULL) {
            fprintf(stderr, "cmsbatch: cannot write report '%s'\n", reportPath);
            free(rows);
            return 2;
        }
        WriteReportHeader();
    }

    while (start < count) {
        int end = start + chunkSize;
        cmsBatchTable* table;
        int i;

        if (end > count) end = count;
        table = cmsBatchTableCreate((cmsUInt32Number) (end - start), 0);
        if (table == NULL) {
            fprintf(stderr, "cmsbatch: cannot create conversion table\n");
            exitCode = 2;
            break;
        }

        for (i = start; i < end; i++) {
            ManifestRow* row = &rows[i];
            cmsBatchRequest request;
            unsigned char* pixels = NULL;
            cmsUInt32Number width = row->width;
            cmsUInt32Number height = row->height;
            cmsBool isPpm = HasExtension(row->image, ".ppm") ||
                            HasExtension(row->image, ".pgm");

            if (!row->intentOk || !row->gamutOk) {
                fprintf(stderr, "cmsbatch: row %d has invalid intent/gamut\n", i);
                memset(&request, 0, sizeof(request));
                request.imagePath = row->image;
                request.pixels = NULL;
                request.width = row->width ? row->width : 1;
                request.height = row->height ? row->height : 1;
                request.inputFormat = TYPE_RGB_8;
                request.outputFormat = TYPE_RGB_8;
                request.intent = row->intentOk ? row->intent : 99u;
                request.gamutPolicy = row->gamutOk ? row->gamut :
                    (cmsBatchGamutPolicy) 99;
                if (row->sourceIcc[0]) request.sourceProfilePath = row->sourceIcc;
                if (row->targetIcc[0]) request.targetProfilePath = row->targetIcc;
                cmsBatchTableAdd(table, &request);
                continue;
            }

            if (isPpm)
                pixels = LoadPpm(row->image, &width, &height);
            else
                pixels = LoadRaw(row->image, width, height);

            if (pixels == NULL) {
                fprintf(stderr, "cmsbatch: row %d cannot load image '%s'\n",
                        i, row->image);
                /* Add a request with NULL pixels so validation records the
                 * failure in the report. */
                memset(&request, 0, sizeof(request));
                request.imagePath = row->image;
                request.width = width ? width : 1;
                request.height = height ? height : 1;
                request.inputFormat = TYPE_RGB_8;
                request.outputFormat = TYPE_RGB_8;
                request.intent = row->intent;
                request.gamutPolicy = row->gamut;
                if (row->sourceIcc[0]) request.sourceProfilePath = row->sourceIcc;
                if (row->targetIcc[0]) request.targetProfilePath = row->targetIcc;
                cmsBatchTableAdd(table, &request);
                continue;
            }

            memset(&request, 0, sizeof(request));
            request.imagePath = row->image;
            request.pixels = pixels;
            request.width = width;
            request.height = height;
            request.inputFormat = TYPE_RGB_8;
            request.inputRowBytes = 0;
            request.outputFormat = TYPE_RGB_8;
            request.outputRowBytes = 0;
            if (row->sourceIcc[0]) request.sourceProfilePath = row->sourceIcc;
            if (row->targetIcc[0]) request.targetProfilePath = row->targetIcc;
            request.intent = row->intent;
            request.blackPointCompensation = row->bpc;
            request.gamutPolicy = row->gamut;
            cmsBatchTableAdd(table, &request);

            row->width = width;
            row->height = height;
            row->pixels = pixels;
        }

        cmsBatchRun(table, threads);

        for (i = start; i < end; i++) {
            ManifestRow* row = &rows[i];
            cmsUInt32Number localIndex = (cmsUInt32Number) (i - start);
            const cmsBatchRecord* record = cmsBatchTableGetRecord(table, localIndex);
            char outputPath[512];

            if (record == NULL) continue;

            WriteReportRow((cmsUInt32Number) i, row, record);

            if (record->status == CMS_BATCH_OK) totalOk++;
            else if (record->status == CMS_BATCH_OK_WITH_WARNINGS) totalWarn++;
            else { totalError++; exitCode = 1; }
            totalOob += record->oobPixelCount;

            if (record->validated && record->outputPixels != NULL) {
                const char* out = row->output[0] ? row->output : NULL;
                if (out == NULL) {
                    const char* dot = strrchr(row->image, '.');
                    size_t baseLen = dot ? (size_t) (dot - row->image) : strlen(row->image);
                    snprintf(outputPath, sizeof(outputPath), "%.*s.cmsbatch.ppm",
                             (int) baseLen, row->image);
                    out = outputPath;
                }
                if (HasExtension(out, ".raw") || HasExtension(out, ".rgb"))
                    WriteRaw(out, (const unsigned char*) record->outputPixels,
                             record->width, record->height);
                else
                    WritePpm(out, (const unsigned char*) record->outputPixels,
                             record->width, record->height);
            }
        }

        cmsBatchTableDestroy(table);
        for (i = start; i < end; i++) {
            free(rows[i].pixels);
            rows[i].pixels = NULL;
        }
        start = end;
    }

    if (g_report != NULL) {
        fclose(g_report);
        g_report = NULL;
    }
    free(rows);

    printf("cmsbatch: %d rows in %.1f ms | ok=%u warnings=%u errors=%u "
           "oob_pixels=%u | report=%s\n",
           count, NowMs() - tStart, totalOk, totalWarn, totalError, totalOob,
           reportPath ? reportPath : "<none>");
    return exitCode;
}

/* ----------------------------------------------------------------------- */
/* Benchmark: 1000 x 4K conversions through the batch API                */
/* ----------------------------------------------------------------------- */

static int RunBench(int images, int width, int height, cmsUInt32Number threads)
{
    size_t pixels = (size_t) width * height;
    unsigned char* input = (unsigned char*) malloc(pixels * 3);
    unsigned char* output = (unsigned char*) malloc(pixels * 3);
    cmsHPROFILE srgb = cmsCreate_sRGBProfile();
    cmsCIExyY white = { 0.3127, 0.3290, 1.0 };
    cmsCIExyYTRIPLE p3 = {
        { 0.6800, 0.3200, 1.0 },
        { 0.2650, 0.6900, 1.0 },
        { 0.1500, 0.0600, 1.0 }
    };
    cmsToneCurve* gamma = cmsBuildGamma(NULL, 2.2);
    cmsToneCurve* transfer[3] = { gamma, gamma, gamma };
    cmsHPROFILE wide = cmsCreateRGBProfile(&white, &p3, transfer);
    cmsBatchTable* table;
    cmsBatchRequest request;
    double t0, elapsed;
    int rc = 0;

    if (input == NULL || output == NULL || srgb == NULL || wide == NULL) {
        fprintf(stderr, "cmsbatch bench: allocation/profile failure\n");
        return 2;
    }
    for (size_t i = 0; i < pixels * 3; i++)
        input[i] = (unsigned char) ((i * 37u + (i >> 4) * 13u + 11u) & 0xFFu);

    table = cmsBatchTableCreate(1, 0);
    memset(&request, 0, sizeof(request));
    request.pixels = input;
    request.width = (cmsUInt32Number) width;
    request.height = (cmsUInt32Number) height;
    request.inputFormat = TYPE_RGB_8;
    request.sourceProfile = wide;
    request.targetProfile = srgb;
    request.outputFormat = TYPE_RGB_8;
    request.outputPixels = output;
    request.intent = INTENT_RELATIVE_COLORIMETRIC;
    request.blackPointCompensation = TRUE;
    request.gamutPolicy = CMS_BATCH_GAMUT_CLIP;
    cmsBatchTableAdd(table, &request);

    cmsBatchRun(table, threads);  /* warm-up + chain build */

    t0 = NowMs();
    for (int i = 0; i < images; i++) {
        cmsBatchStatus st = cmsBatchRun(table, threads);
        if (st != CMS_BATCH_OK && st != CMS_BATCH_OK_WITH_WARNINGS) {
            fprintf(stderr, "cmsbatch bench: run %d failed: %s\n", i,
                    cmsBatchStatusString(st));
            rc = 1;
            break;
        }
    }
    elapsed = NowMs() - t0;

    printf("cmsbatch bench: %d x %dx%d RGB8 in %.1f ms "
           "(%.2f ms/image, %.0f MPix/s, threads=%u) gate=20000ms %s\n",
           images, width, height, elapsed, elapsed / images,
           (double) images * pixels / 1.0e6 / (elapsed / 1000.0),
           threads == 0 ? cmsBatchAvailableThreads() : threads,
           elapsed <= 20000.0 ? "PASS" : "FAIL");
    if (elapsed > 20000.0) rc = 1;

    cmsBatchTableDestroy(table);
    cmsFreeToneCurve(gamma);
    cmsCloseProfile(wide);
    cmsCloseProfile(srgb);
    free(input);
    free(output);
    return rc;
}

static void Usage(const char* argv0)
{
    fprintf(stderr,
        "Usage:\n"
        "  %s --manifest <file.csv> [--report <out.csv>] [--threads N] [--chunk N]\n"
        "  %s bench [--images 1000] [--width 3840] [--height 2160] [--threads N]\n"
        "\n"
        "Manifest columns (header optional):\n"
        "  image,source_icc,target_icc,intent,bpc,gamut,output[,width,height]\n"
        "  intent: 0..3 or perceptual|relative|saturation|absolute\n"
        "  bpc:    1/0/true/false\n"
        "  gamut:  clip|report|mark|reject\n",
        argv0, argv0);
}

int main(int argc, char** argv)
{
    const char* manifest = NULL;
    const char* report = NULL;
    cmsUInt32Number threads = 0;
    int chunk = 8;
    int bench = 0;
    int images = 1000, width = 3840, height = 2160;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--manifest") == 0 && i + 1 < argc)
            manifest = argv[++i];
        else if (strcmp(argv[i], "--report") == 0 && i + 1 < argc)
            report = argv[++i];
        else if (strcmp(argv[i], "--threads") == 0 && i + 1 < argc)
            threads = (cmsUInt32Number) atoi(argv[++i]);
        else if (strcmp(argv[i], "--chunk") == 0 && i + 1 < argc)
            chunk = atoi(argv[++i]);
        else if (strcmp(argv[i], "bench") == 0)
            bench = 1;
        else if (strcmp(argv[i], "--images") == 0 && i + 1 < argc)
            images = atoi(argv[++i]);
        else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc)
            width = atoi(argv[++i]);
        else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc)
            height = atoi(argv[++i]);
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            Usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "cmsbatch: unknown argument '%s'\n", argv[i]);
            Usage(argv[0]);
            return 2;
        }
    }

    if (bench)
        return RunBench(images, width, height, threads);
    if (manifest == NULL) {
        Usage(argv[0]);
        return 2;
    }
    if (chunk < 1) chunk = 1;
    return RunManifest(manifest, report, threads, chunk);
}
