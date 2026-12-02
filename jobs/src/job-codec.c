#include "job-codec.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>

#define MAX_DIMENSIONS 4

static void SetError(char *error, size_t capacity, const char *format, ...) __attribute__((format(printf, 3, 4)));

static void SetError(char *error, size_t capacity, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    if (capacity > 0) vsnprintf(error, capacity, format, arguments);
    va_end(arguments);
}

void AssignedJobFree(AssignedJob *job) {
    for (size_t position = 0; position < job->viewCount; position++) ViewFree(&job->views[position]);
    free(job->views);
    job->views = NULL;
    job->viewCount = 0;
}

/* ----- decoding ----- */

typedef struct {
    int64_t shape[MAX_DIMENSIONS];
    size_t dimensions;
    const unsigned char *data;
    size_t dataLength;
    bool compressed;
    char dtype[8];
} ArrayBlob;

static bool ParseBlob(const unsigned char *span, size_t length, ArrayBlob *blob, char *error, size_t errorCapacity) {
    char compression[16];
    memset(blob, 0, sizeof(*blob));
    if (!MpGetString(span, length, "dtype", blob->dtype, sizeof(blob->dtype)) || !MpGetString(span, length, "compression", compression, sizeof(compression)) ||
        !MpGetBin(span, length, "data", &blob->data, &blob->dataLength)) {
        SetError(error, errorCapacity, "an array has no dtype, compression or data");
        return false;
    }
    if (strcmp(compression, "zstd") != 0 && strcmp(compression, "none") != 0) {
        SetError(error, errorCapacity, "unknown compression '%s'", compression);
        return false;
    }
    blob->compressed = strcmp(compression, "zstd") == 0;
    MpReader reader;
    size_t count;
    if (!MpOpenArray(span, length, "shape", &reader, &count) || count < 1 || count > MAX_DIMENSIONS) {
        SetError(error, errorCapacity, "array shape must have 1 to %d dimensions", MAX_DIMENSIONS);
        return false;
    }
    blob->dimensions = count;
    for (size_t axis = 0; axis < count; axis++) {
        MpValue item;
        if (!MpReadValue(&reader, &item) || item.type != MP_UINT || item.unsignedInteger > INT32_MAX) {
            SetError(error, errorCapacity, "array shape must hold non-negative integers");
            return false;
        }
        blob->shape[axis] = (int64_t)item.unsignedInteger;
    }
    return true;
}

/* Raw bytes of the blob: the decompressed output is capped at the size the shape announces, so a payload from the
 * network cannot inflate without bound. The result is malloc'ed. */
static unsigned char *BlobBytes(const ArrayBlob *blob, size_t expected, char *error, size_t errorCapacity) {
    unsigned char *bytes = malloc(expected > 0 ? expected : 1);
    if (bytes == NULL) {
        SetError(error, errorCapacity, "out of memory");
        return NULL;
    }
    size_t produced;
    if (blob->compressed) {
        produced = ZSTD_decompress(bytes, expected, blob->data, blob->dataLength);
        if (ZSTD_isError(produced)) {
            SetError(error, errorCapacity, "array blob does not decompress to %zu bytes: %s", expected, ZSTD_getErrorName(produced));
            free(bytes);
            return NULL;
        }
    } else {
        produced = blob->dataLength;
        if (produced == expected) memcpy(bytes, blob->data, expected);
    }
    if (produced != expected) {
        SetError(error, errorCapacity, "array blob holds %zu bytes, shape needs %zu", produced, expected);
        free(bytes);
        return NULL;
    }
    return bytes;
}

static bool DtypeIs(const ArrayBlob *blob, const char *first, const char *second) {
    return strcmp(blob->dtype, first) == 0 || strcmp(blob->dtype, second) == 0;
}

static bool ParseIntrinsics(const unsigned char *view, size_t length, Intrinsics *k) {
    const unsigned char *span;
    size_t spanLength;
    double width, height;
    if (!MpFindSpan(view, length, "intrinsics", &span, &spanLength)) return false;
    if (!MpGetNumber(span, spanLength, "fx", &k->fx) || !MpGetNumber(span, spanLength, "fy", &k->fy) || !MpGetNumber(span, spanLength, "cx", &k->cx) ||
        !MpGetNumber(span, spanLength, "cy", &k->cy) || !MpGetNumber(span, spanLength, "width", &width) || !MpGetNumber(span, spanLength, "height", &height)) {
        return false;
    }
    k->width = (int)width;
    k->height = (int)height;
    return isfinite(k->fx) && isfinite(k->fy) && isfinite(k->cx) && isfinite(k->cy);
}

static bool ParseViewPixels(const unsigned char *viewSpan, size_t viewLength, View *view, char *error, size_t errorCapacity) {
    const unsigned char *rgbSpan, *depthSpan;
    size_t rgbLength, depthLength;
    ArrayBlob rgb, depth;
    if (!MpFindSpan(viewSpan, viewLength, "rgb", &rgbSpan, &rgbLength) || !MpFindSpan(viewSpan, viewLength, "depthM", &depthSpan, &depthLength) ||
        !ParseBlob(rgbSpan, rgbLength, &rgb, error, errorCapacity) || !ParseBlob(depthSpan, depthLength, &depth, error, errorCapacity)) {
        if (error[0] == '\0') SetError(error, errorCapacity, "a view has no rgb or depth");
        return false;
    }
    if (rgb.dimensions != 3 || rgb.shape[2] != 3 || depth.dimensions != 2 || rgb.shape[0] != depth.shape[0] || rgb.shape[1] != depth.shape[1] ||
        !DtypeIs(&rgb, "|u1", "<u1") || !DtypeIs(&depth, "<f4", "<f4") || depth.shape[0] < 1 || depth.shape[1] < 1 ||
        (uint64_t)depth.shape[0] * (uint64_t)depth.shape[1] > MAX_VIEW_PIXELS) {
        SetError(error, errorCapacity, "view %u has an rgb or depth array that is not uint8 HxWx3 and float32 HxW of the same size", view->index);
        return false;
    }
    view->height = (int)depth.shape[0];
    view->width = (int)depth.shape[1];
    size_t pixels = (size_t)view->width * (size_t)view->height;
    view->rgb = BlobBytes(&rgb, pixels * 3, error, errorCapacity);
    view->depthM = view->rgb != NULL ? (float *)BlobBytes(&depth, pixels * sizeof(float), error, errorCapacity) : NULL;
    return view->rgb != NULL && view->depthM != NULL;
}

static bool ParseView(const unsigned char *span, size_t length, View *view, char *error, size_t errorCapacity) {
    memset(view, 0, sizeof(*view));
    int64_t index;
    if (!MpGetInt(span, length, "index", &index) || index < 0 || index > UINT32_MAX || !ParseIntrinsics(span, length, &view->intrinsics) ||
        !MpGetNumberArray(span, length, "rotation", view->rotation, 9) || !MpGetNumberArray(span, length, "translationMm", view->translationMm, 3)) {
        SetError(error, errorCapacity, "a view has missing or invalid fields");
        return false;
    }
    view->index = (uint32_t)index;
    error[0] = '\0';
    if (!ParseViewPixels(span, length, view, error, errorCapacity)) {
        ViewFree(view);
        return false;
    }
    return true;
}

static bool ParseGrid(const unsigned char *payload, size_t size, GridSpec *grid) {
    const unsigned char *span;
    size_t length;
    if (!MpFindSpan(payload, size, "grid", &span, &length)) return false;
    if (!MpGetNumberArray(span, length, "originMm", grid->originMm, 3) || !MpGetNumber(span, length, "voxelMm", &grid->voxelMm) || !MpGetIntArray(span, length, "shape", grid->shape, 3)) return false;
    return grid->voxelMm > 0 && isfinite(grid->voxelMm) && grid->shape[0] >= 1 && grid->shape[1] >= 1 && grid->shape[2] >= 1;
}

static bool ReadParameter(const unsigned char *map, size_t length, const char *name, double *out) {
    MpValue value;
    if (!MpFindKey(map, length, name, &value)) return true;
    return MpNumber(&value, out) && isfinite(*out);
}

static bool ReadCount(const unsigned char *map, size_t length, const char *name, int64_t *out) {
    MpValue value;
    if (!MpFindKey(map, length, name, &value)) return true;
    double number;
    if (!MpNumber(&value, &number) || !isfinite(number)) return false;
    *out = (int64_t)number;
    return true;
}

static bool ParseParams(const unsigned char *payload, size_t size, double truncationMm, PreprocessParams *params, FusionSettings *fusion, char *error, size_t errorCapacity) {
    *params = PreprocessDefaults();
    *fusion = FusionDefaults();
    fusion->truncationMm = truncationMm;
    const unsigned char *paramsSpan, *preprocessSpan;
    size_t paramsLength, preprocessLength;
    if (!MpFindSpan(payload, size, "params", &paramsSpan, &paramsLength)) {
        SetError(error, errorCapacity, "the job has no params");
        return false;
    }
    if (MpFindSpan(paramsSpan, paramsLength, "preprocess", &preprocessSpan, &preprocessLength)) {
        bool ok = ReadParameter(preprocessSpan, preprocessLength, "minDepthMm", &params->minDepthMm) && ReadParameter(preprocessSpan, preprocessLength, "maxDepthMm", &params->maxDepthMm) &&
                  ReadParameter(preprocessSpan, preprocessLength, "plateMarginMm", &params->plateMarginMm) && ReadParameter(preprocessSpan, preprocessLength, "maxHeightMm", &params->maxHeightMm) &&
                  ReadParameter(preprocessSpan, preprocessLength, "cylinderRadiusMm", &params->cylinderRadiusMm) && ReadParameter(preprocessSpan, preprocessLength, "supportDepthMm", &params->supportDepthMm) &&
                  ReadCount(preprocessSpan, preprocessLength, "minSupportPixels", &params->minSupportPixels) && ReadCount(preprocessSpan, preprocessLength, "minComponentPixels", &params->minComponentPixels) &&
                  ReadParameter(preprocessSpan, preprocessLength, "minIncidenceCosine", &params->minIncidenceCosine) && ReadParameter(preprocessSpan, preprocessLength, "referenceDepthMm", &params->referenceDepthMm);
        if (!ok) {
            SetError(error, errorCapacity, "a preprocess parameter is not a number");
            return false;
        }
    }
    MpValue flag;
    if (MpFindKey(paramsSpan, paramsLength, "weights", &flag)) {
        if (flag.type != MP_BOOL) {
            SetError(error, errorCapacity, "params.weights and params.bilinear must be booleans");
            return false;
        }
        fusion->weights = flag.boolean;
    }
    if (MpFindKey(paramsSpan, paramsLength, "bilinear", &flag)) {
        if (flag.type != MP_BOOL) {
            SetError(error, errorCapacity, "params.weights and params.bilinear must be booleans");
            return false;
        }
        fusion->bilinear = flag.boolean;
    }
    return true;
}

static bool SameHeader(const AssignedJob *first, const AssignedJob *other) {
    return memcmp(first->grid.originMm, other->grid.originMm, sizeof(first->grid.originMm)) == 0 && first->grid.voxelMm == other->grid.voxelMm &&
           memcmp(first->grid.shape, other->grid.shape, sizeof(first->grid.shape)) == 0 && first->fusion.truncationMm == other->fusion.truncationMm &&
           first->fusion.weights == other->fusion.weights && first->fusion.bilinear == other->fusion.bilinear && memcmp(&first->params, &other->params, sizeof(first->params)) == 0;
}

bool AssignJobId(const unsigned char *payload, size_t size, char *out, size_t capacity) {
    return MpGetString(payload, size, "jobId", out, capacity);
}

void AssemblerInit(AssignAssembler *assembler) {
    memset(assembler, 0, sizeof(*assembler));
}

void AssemblerReset(AssignAssembler *assembler) {
    if (assembler->partViews != NULL) {
        for (int64_t part = 0; part < assembler->parts; part++) {
            for (size_t position = 0; position < assembler->partViewCounts[part]; position++) ViewFree(&assembler->partViews[part][position]);
            free(assembler->partViews[part]);
        }
    }
    free(assembler->partViews);
    free(assembler->partViewCounts);
    free(assembler->seen);
    AssemblerInit(assembler);
}

const char *AssemblerJobId(const AssignAssembler *assembler) {
    return assembler->active ? assembler->jobId : NULL;
}

static bool StartCollecting(AssignAssembler *assembler, const char *jobId, int64_t parts, char *error, size_t errorCapacity) {
    if (parts > MAX_JOB_PARTS) {
        SetError(error, errorCapacity, "job '%s' announces %lld parts, above %d", jobId, (long long)parts, MAX_JOB_PARTS);
        return false;
    }
    assembler->seen = calloc((size_t)parts, sizeof(bool));
    assembler->partViews = calloc((size_t)parts, sizeof(View *));
    assembler->partViewCounts = calloc((size_t)parts, sizeof(size_t));
    if (assembler->seen == NULL || assembler->partViews == NULL || assembler->partViewCounts == NULL) {
        SetError(error, errorCapacity, "out of memory");
        return false;
    }
    snprintf(assembler->jobId, sizeof(assembler->jobId), "%s", jobId);
    assembler->parts = parts;
    assembler->active = true;
    return true;
}

static bool DecodeViews(const unsigned char *payload, size_t size, View **views, size_t *count, char *error, size_t errorCapacity) {
    MpReader reader;
    size_t length;
    if (!MpOpenArray(payload, size, "views", &reader, &length)) {
        SetError(error, errorCapacity, "the job has no views");
        return false;
    }
    *views = calloc(length > 0 ? length : 1, sizeof(View));
    if (*views == NULL) {
        SetError(error, errorCapacity, "out of memory");
        return false;
    }
    for (size_t position = 0; position < length; position++) {
        const unsigned char *span;
        size_t spanLength;
        if (!MpNextSpan(&reader, &span, &spanLength) || !ParseView(span, spanLength, &(*views)[position], error, errorCapacity)) {
            for (size_t done = 0; done < position; done++) ViewFree(&(*views)[done]);
            free(*views);
            *views = NULL;
            if (error[0] == '\0') SetError(error, errorCapacity, "a view entry is not a map");
            return false;
        }
    }
    *count = length;
    return true;
}

static AssembleStatus Fail(AssignAssembler *assembler) {
    AssemblerReset(assembler);
    return ASSEMBLE_INVALID;
}

static void MoveViewsInto(AssignAssembler *assembler, AssignedJob *job) {
    size_t total = 0;
    for (int64_t part = 0; part < assembler->parts; part++) total += assembler->partViewCounts[part];
    *job = assembler->header;
    job->views = calloc(total > 0 ? total : 1, sizeof(View));
    job->viewCount = 0;
    for (int64_t part = 0; part < assembler->parts; part++) {
        for (size_t position = 0; position < assembler->partViewCounts[part]; position++) job->views[job->viewCount++] = assembler->partViews[part][position];
        free(assembler->partViews[part]);
        assembler->partViews[part] = NULL;
        assembler->partViewCounts[part] = 0;
    }
}

AssembleStatus AssemblerAdd(AssignAssembler *assembler, const unsigned char *payload, size_t size, AssignedJob *job, char *error, size_t errorCapacity) {
    error[0] = '\0';
    char jobId[JOB_ID_BYTES];
    int64_t part, parts;
    double truncationMm;
    if (!MpIsValidMap(payload, size) || !AssignJobId(payload, size, jobId, sizeof(jobId)) || !MpGetInt(payload, size, "part", &part) || !MpGetInt(payload, size, "parts", &parts) ||
        !MpGetNumber(payload, size, "truncationMm", &truncationMm) || parts < 1 || part < 0 || part >= parts) {
        SetError(error, errorCapacity, "the job part has missing or invalid fields");
        return Fail(assembler);
    }
    if (assembler->active && strcmp(assembler->jobId, jobId) != 0) {
        SetError(error, errorCapacity, "job '%s' arrived while '%s' is incomplete", jobId, assembler->jobId);
        return Fail(assembler);
    }
    if (!assembler->active && !StartCollecting(assembler, jobId, parts, error, errorCapacity)) return Fail(assembler);
    if (parts != assembler->parts) {
        SetError(error, errorCapacity, "job '%s' changed its part count from %lld to %lld", jobId, (long long)assembler->parts, (long long)parts);
        return Fail(assembler);
    }
    if (assembler->seen[part]) {
        SetError(error, errorCapacity, "part %lld of job '%s' arrived twice", (long long)part, jobId);
        return Fail(assembler);
    }
    AssignedJob header;
    memset(&header, 0, sizeof(header));
    snprintf(header.jobId, sizeof(header.jobId), "%s", jobId);
    if (!ParseGrid(payload, size, &header.grid) || !ParseParams(payload, size, truncationMm, &header.params, &header.fusion, error, errorCapacity)) {
        if (error[0] == '\0') SetError(error, errorCapacity, "the job has an invalid grid");
        return Fail(assembler);
    }
    if (assembler->received > 0 && !SameHeader(&assembler->header, &header)) {
        SetError(error, errorCapacity, "parts of job '%s' disagree on grid or parameters", jobId);
        return Fail(assembler);
    }
    assembler->header = header;
    if (!DecodeViews(payload, size, &assembler->partViews[part], &assembler->partViewCounts[part], error, errorCapacity)) return Fail(assembler);
    assembler->seen[part] = true;
    if (++assembler->received < assembler->parts) return ASSEMBLE_PENDING;
    MoveViewsInto(assembler, job);
    AssemblerReset(assembler);
    return ASSEMBLE_COMPLETE;
}

/* ----- encoding ----- */

static void WriteBlob(MpWriter *out, const char *dtype, const int64_t *shape, size_t dimensions, const unsigned char *compressed, size_t compressedBytes) {
    MpMapHeader(out, 4);
    MpStr(out, "dtype");
    MpStr(out, dtype);
    MpStr(out, "shape");
    MpArrayHeader(out, (uint32_t)dimensions);
    for (size_t axis = 0; axis < dimensions; axis++) MpUint(out, (uint64_t)shape[axis]);
    MpStr(out, "compression");
    MpStr(out, "zstd");
    MpStr(out, "data");
    MpBin(out, compressed, compressedBytes);
}

static bool WriteCompressedBytes(MpWriter *out, const char *dtype, const void *data, size_t byteCount, const int64_t *shape, size_t dimensions, size_t *payloadBytes) {
    size_t bound = ZSTD_compressBound(byteCount);
    unsigned char *compressed = malloc(bound);
    if (compressed == NULL) return false;
    size_t produced = ZSTD_compress(compressed, bound, data, byteCount, ZSTD_LEVEL);
    if (ZSTD_isError(produced)) {
        free(compressed);
        return false;
    }
    WriteBlob(out, dtype, shape, dimensions, compressed, produced);
    *payloadBytes += produced;
    free(compressed);
    return true;
}

static bool WriteCompressedFloats(MpWriter *out, const float *data, size_t count, const int64_t *shape, size_t dimensions, size_t *payloadBytes) {
    return WriteCompressedBytes(out, "<f4", data, count * sizeof(float), shape, dimensions, payloadBytes);
}

void EncodedBlocksInit(EncodedBlockList *list) {
    memset(list, 0, sizeof(*list));
}

void EncodedBlocksFree(EncodedBlockList *list) {
    for (size_t position = 0; position < list->count; position++) MpWriterFree(&list->items[position].encoded);
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static bool EncodeBlock(EncodedBlock *encoded, const VolumeBlock *block) {
    MpWriterInit(&encoded->encoded);
    encoded->payloadBytes = 0;
    size_t voxels = (size_t)(block->shape[0] * block->shape[1] * block->shape[2]);
    int64_t colorShape[4] = {block->shape[0], block->shape[1], block->shape[2], 3};
    MpMapHeader(&encoded->encoded, 5);
    MpStr(&encoded->encoded, "startIndex");
    MpArrayHeader(&encoded->encoded, 3);
    for (int axis = 0; axis < 3; axis++) MpUint(&encoded->encoded, (uint64_t)block->start[axis]);
    MpStr(&encoded->encoded, "shape");
    MpArrayHeader(&encoded->encoded, 3);
    for (int axis = 0; axis < 3; axis++) MpUint(&encoded->encoded, (uint64_t)block->shape[axis]);
    MpStr(&encoded->encoded, "tsdf");
    bool ok = WriteCompressedFloats(&encoded->encoded, block->tsdf, voxels, block->shape, 3, &encoded->payloadBytes);
    MpStr(&encoded->encoded, "weight");
    ok = ok && WriteCompressedFloats(&encoded->encoded, block->weight, voxels, block->shape, 3, &encoded->payloadBytes);
    MpStr(&encoded->encoded, "color");
    ok = ok && WriteCompressedFloats(&encoded->encoded, block->color, voxels * 3, colorShape, 4, &encoded->payloadBytes);
    return ok && !encoded->encoded.failed;
}

bool EncodedBlocksAdd(EncodedBlockList *list, const VolumeBlock *block) {
    if (list->count == list->capacity) {
        size_t capacity = list->capacity ? list->capacity * 2 : 64;
        EncodedBlock *grown = realloc(list->items, capacity * sizeof(EncodedBlock));
        if (grown == NULL) return false;
        list->items = grown;
        list->capacity = capacity;
    }
    EncodedBlock *encoded = &list->items[list->count];
    if (!EncodeBlock(encoded, block)) {
        MpWriterFree(&encoded->encoded);
        return false;
    }
    list->count++;
    return true;
}

static void WriteResultHeader(MpWriter *out, const char *jobId, int64_t part, int64_t parts, bool ok, const char *error, double elapsedS) {
    MpMapHeader(out, 9);
    MpStr(out, "jobId");
    MpStr(out, jobId);
    MpStr(out, "part");
    MpUint(out, (uint64_t)part);
    MpStr(out, "parts");
    MpUint(out, (uint64_t)parts);
    MpStr(out, "status");
    MpStr(out, ok ? "ok" : "error");
    MpStr(out, "error");
    MpStr(out, error);
    MpStr(out, "elapsedS");
    MpFloat64(out, elapsedS);
}

static void WriteStatistics(MpWriter *out, const uint32_t *viewIndices, const double *keptPercent, size_t viewCount, bool first) {
    size_t shown = first ? viewCount : 0;
    MpStr(out, "viewIndices");
    MpArrayHeader(out, (uint32_t)shown);
    for (size_t position = 0; position < shown; position++) MpUint(out, viewIndices[position]);
    MpStr(out, "keptPercent");
    MpArrayHeader(out, (uint32_t)shown);
    for (size_t position = 0; position < shown; position++) MpFloat64(out, keptPercent[position]);
}

/* Parts are cut where adding a block would pass MAX_PART_BYTES of compressed data, and the first part always exists. */
static size_t NextGroupEnd(const EncodedBlockList *blocks, size_t start) {
    size_t bytes = 0, end = start;
    while (end < blocks->count && (end == start || bytes + blocks->items[end].payloadBytes <= MAX_PART_BYTES)) bytes += blocks->items[end++].payloadBytes;
    return end;
}

bool SendResultParts(const char *jobId, double elapsedS, const uint32_t *viewIndices, const double *keptPercent, size_t viewCount, const EncodedBlockList *blocks, PartSender send, void *user) {
    size_t groupCount = 0;
    for (size_t start = 0; start < blocks->count || groupCount == 0; start = NextGroupEnd(blocks, start)) groupCount++;
    size_t start = 0;
    for (size_t group = 0; group < groupCount; group++) {
        size_t end = NextGroupEnd(blocks, start);
        MpWriter payload;
        MpWriterInit(&payload);
        WriteResultHeader(&payload, jobId, (int64_t)group, (int64_t)groupCount, true, "", elapsedS);
        WriteStatistics(&payload, viewIndices, keptPercent, viewCount, group == 0);
        MpStr(&payload, "blocks");
        MpArrayHeader(&payload, (uint32_t)(end - start));
        for (size_t position = start; position < end; position++) {
            MpRaw(&payload, blocks->items[position].encoded.data, blocks->items[position].encoded.size);
        }
        bool sent = !payload.failed && send(payload.data, payload.size, user);
        MpWriterFree(&payload);
        if (!sent) return false;
        start = end;
    }
    return true;
}

bool SendErrorResult(const char *jobId, const char *message, PartSender send, void *user) {
    MpWriter payload;
    MpWriterInit(&payload);
    WriteResultHeader(&payload, jobId, 0, 1, false, message, 0.0);
    WriteStatistics(&payload, NULL, NULL, 0, true);
    MpStr(&payload, "blocks");
    MpArrayHeader(&payload, 0);
    bool sent = !payload.failed && send(payload.data, payload.size, user);
    MpWriterFree(&payload);
    return sent;
}

/* ----- coordinator side: JOB_ASSIGN encoding ----- */

typedef struct {
    MpWriter bytes;
    size_t blobBytes;
} ViewPayload;

static bool EncodeView(const View *view, ViewPayload *out) {
    MpWriterInit(&out->bytes);
    out->blobBytes = 0;
    size_t pixels = (size_t)view->width * (size_t)view->height;
    int64_t rgbShape[3] = {view->height, view->width, 3}, depthShape[2] = {view->height, view->width};
    const Intrinsics *k = &view->intrinsics;
    MpWriter *w = &out->bytes;
    MpMapHeader(w, 6);
    MpStr(w, "index");
    MpUint(w, view->index);
    MpStr(w, "intrinsics");
    MpMapHeader(w, 6);
    MpStr(w, "fx");
    MpFloat64(w, k->fx);
    MpStr(w, "fy");
    MpFloat64(w, k->fy);
    MpStr(w, "cx");
    MpFloat64(w, k->cx);
    MpStr(w, "cy");
    MpFloat64(w, k->cy);
    MpStr(w, "width");
    MpUint(w, (uint64_t)k->width);
    MpStr(w, "height");
    MpUint(w, (uint64_t)k->height);
    MpStr(w, "rotation");
    MpArrayHeader(w, 9);
    for (int item = 0; item < 9; item++) MpFloat64(w, view->rotation[item]);
    MpStr(w, "translationMm");
    MpArrayHeader(w, 3);
    for (int item = 0; item < 3; item++) MpFloat64(w, view->translationMm[item]);
    MpStr(w, "rgb");
    bool ok = WriteCompressedBytes(w, "|u1", view->rgb, pixels * 3, rgbShape, 3, &out->blobBytes);
    MpStr(w, "depthM");
    ok = ok && WriteCompressedBytes(w, "<f4", view->depthM, pixels * sizeof(float), depthShape, 2, &out->blobBytes);
    return ok && !w->failed;
}

static void WriteAssignHeader(MpWriter *out, const char *jobId, size_t part, size_t parts, const GridSpec *grid, const PreprocessParams *params, const FusionSettings *fusion, size_t viewsInPart) {
    MpMapHeader(out, 7);
    MpStr(out, "jobId");
    MpStr(out, jobId);
    MpStr(out, "part");
    MpUint(out, part);
    MpStr(out, "parts");
    MpUint(out, parts);
    MpStr(out, "grid");
    MpMapHeader(out, 3);
    MpStr(out, "originMm");
    MpArrayHeader(out, 3);
    for (int axis = 0; axis < 3; axis++) MpFloat64(out, grid->originMm[axis]);
    MpStr(out, "voxelMm");
    MpFloat64(out, grid->voxelMm);
    MpStr(out, "shape");
    MpArrayHeader(out, 3);
    for (int axis = 0; axis < 3; axis++) MpUint(out, (uint64_t)grid->shape[axis]);
    MpStr(out, "truncationMm");
    MpFloat64(out, fusion->truncationMm);
    MpStr(out, "params");
    MpMapHeader(out, 3);
    MpStr(out, "preprocess");
    MpMapHeader(out, 10);
    MpStr(out, "minDepthMm");
    MpFloat64(out, params->minDepthMm);
    MpStr(out, "maxDepthMm");
    MpFloat64(out, params->maxDepthMm);
    MpStr(out, "plateMarginMm");
    MpFloat64(out, params->plateMarginMm);
    MpStr(out, "maxHeightMm");
    MpFloat64(out, params->maxHeightMm);
    MpStr(out, "cylinderRadiusMm");
    MpFloat64(out, params->cylinderRadiusMm);
    MpStr(out, "supportDepthMm");
    MpFloat64(out, params->supportDepthMm);
    MpStr(out, "minSupportPixels");
    MpInt(out, params->minSupportPixels);
    MpStr(out, "minComponentPixels");
    MpInt(out, params->minComponentPixels);
    MpStr(out, "minIncidenceCosine");
    MpFloat64(out, params->minIncidenceCosine);
    MpStr(out, "referenceDepthMm");
    MpFloat64(out, params->referenceDepthMm);
    MpStr(out, "weights");
    MpBool(out, fusion->weights);
    MpStr(out, "bilinear");
    MpBool(out, fusion->bilinear);
    MpStr(out, "views");
    MpArrayHeader(out, (uint32_t)viewsInPart);
}

/* Views go into a part until the next one would pass MAX_PART_BYTES of compressed pixels; the first part always exists. */
static size_t NextViewGroupEnd(const ViewPayload *payloads, size_t count, size_t start) {
    size_t bytes = 0, end = start;
    while (end < count && (end == start || bytes + payloads[end].blobBytes <= MAX_PART_BYTES)) bytes += payloads[end++].blobBytes;
    return end;
}

bool SendAssignParts(const char *jobId, const GridSpec *grid, const PreprocessParams *params, const FusionSettings *fusion, const View *const *views, size_t viewCount,
                     PartSender send, void *user, size_t *sentBytes, char *error, size_t errorCapacity) {
    ViewPayload *payloads = calloc(viewCount > 0 ? viewCount : 1, sizeof(ViewPayload));
    if (payloads == NULL) {
        SetError(error, errorCapacity, "out of memory");
        return false;
    }
    bool ok = true;
    *sentBytes = 0;
    for (size_t position = 0; position < viewCount && ok; position++) {
        ok = EncodeView(views[position], &payloads[position]);
        *sentBytes += payloads[position].blobBytes;
    }
    size_t groupCount = 0;
    for (size_t start = 0; ok && (start < viewCount || groupCount == 0); start = NextViewGroupEnd(payloads, viewCount, start)) groupCount++;
    size_t start = 0;
    for (size_t group = 0; ok && group < groupCount; group++) {
        size_t end = NextViewGroupEnd(payloads, viewCount, start);
        MpWriter message;
        MpWriterInit(&message);
        WriteAssignHeader(&message, jobId, group, groupCount, grid, params, fusion, end - start);
        for (size_t position = start; position < end; position++) MpRaw(&message, payloads[position].bytes.data, payloads[position].bytes.size);
        ok = !message.failed && send(message.data, message.size, user);
        MpWriterFree(&message);
        start = end;
    }
    for (size_t position = 0; position < viewCount; position++) MpWriterFree(&payloads[position].bytes);
    free(payloads);
    if (!ok) SetError(error, errorCapacity, "could not send the job to the worker");
    return ok;
}

/* ----- coordinator side: JOB_RESULT collection ----- */

void ResultCollectorInit(ResultCollector *collector) {
    memset(collector, 0, sizeof(*collector));
}

void ResultCollectorFree(ResultCollector *collector) {
    if (collector->payloads != NULL) {
        for (int64_t part = 0; part < collector->parts; part++) free(collector->payloads[part]);
    }
    free(collector->payloads);
    free(collector->sizes);
    free(collector->viewIndices);
    free(collector->keptPercent);
    memset(collector, 0, sizeof(*collector));
}

#define MAX_STATISTICS (1u << 20)

static bool ReadFirstPart(ResultCollector *collector, const unsigned char *payload, size_t size) {
    char status[16];
    if (!MpGetString(payload, size, "status", status, sizeof(status)) || (strcmp(status, "ok") != 0 && strcmp(status, "error") != 0) ||
        !MpGetString(payload, size, "error", collector->error, sizeof(collector->error)) || !MpGetNumber(payload, size, "elapsedS", &collector->elapsedS)) {
        return false;
    }
    collector->ok = strcmp(status, "ok") == 0;
    MpReader reader;
    size_t count;
    if (!MpOpenArray(payload, size, "viewIndices", &reader, &count) || count > MAX_STATISTICS) return false;
    collector->viewIndices = calloc(count > 0 ? count : 1, sizeof(uint32_t));
    collector->statCount = count;
    for (size_t position = 0; collector->viewIndices != NULL && position < count; position++) {
        MpValue item;
        if (!MpReadValue(&reader, &item) || item.type != MP_UINT || item.unsignedInteger > UINT32_MAX) return false;
        collector->viewIndices[position] = (uint32_t)item.unsignedInteger;
    }
    size_t keptCount = 0;
    if (MpOpenArray(payload, size, "keptPercent", &reader, &keptCount)) {
        if (keptCount > MAX_STATISTICS) return false;
        collector->keptPercent = calloc(keptCount > 0 ? keptCount : 1, sizeof(double));
        for (size_t position = 0; collector->keptPercent != NULL && position < keptCount; position++) {
            MpValue item;
            if (!MpReadValue(&reader, &item) || !MpNumber(&item, &collector->keptPercent[position])) return false;
        }
        collector->statCount = keptCount;
    } else {
        collector->statCount = 0;
    }
    return collector->viewIndices != NULL;
}

AssembleStatus ResultCollectorAdd(ResultCollector *collector, const unsigned char *payload, size_t size, char *error, size_t errorCapacity) {
    char jobId[JOB_ID_BYTES];
    int64_t part, parts;
    MpReader blocks;
    size_t blockCount;
    if (!MpIsValidMap(payload, size) || !MpGetString(payload, size, "jobId", jobId, sizeof(jobId)) || !MpGetInt(payload, size, "part", &part) || !MpGetInt(payload, size, "parts", &parts) ||
        parts < 1 || part < 0 || part >= parts || !MpOpenArray(payload, size, "blocks", &blocks, &blockCount)) {
        SetError(error, errorCapacity, "the result part has missing or invalid fields");
        return ASSEMBLE_INVALID;
    }
    if (parts > MAX_JOB_PARTS) {
        SetError(error, errorCapacity, "job '%s' announces %lld parts, above %d", jobId, (long long)parts, MAX_JOB_PARTS);
        return ASSEMBLE_INVALID;
    }
    if (!collector->started) {
        collector->payloads = calloc((size_t)parts, sizeof(unsigned char *));
        collector->sizes = calloc((size_t)parts, sizeof(size_t));
        if (collector->payloads == NULL || collector->sizes == NULL) {
            SetError(error, errorCapacity, "out of memory");
            return ASSEMBLE_INVALID;
        }
        snprintf(collector->jobId, sizeof(collector->jobId), "%s", jobId);
        collector->parts = parts;
        collector->started = true;
    } else if (strcmp(collector->jobId, jobId) != 0 || collector->parts != parts || collector->payloads[part] != NULL) {
        SetError(error, errorCapacity, "part %lld of job '%s' does not fit the result being collected", (long long)part, jobId);
        return ASSEMBLE_INVALID;
    }
    collector->payloads[part] = malloc(size);
    if (collector->payloads[part] == NULL) {
        SetError(error, errorCapacity, "out of memory");
        return ASSEMBLE_INVALID;
    }
    memcpy(collector->payloads[part], payload, size);
    collector->sizes[part] = size;
    if (part == 0 && !ReadFirstPart(collector, payload, size)) {
        SetError(error, errorCapacity, "the first result part has missing or invalid statistics");
        return ASSEMBLE_INVALID;
    }
    return ++collector->received == collector->parts ? ASSEMBLE_COMPLETE : ASSEMBLE_PENDING;
}

static bool ReadBlockGeometry(const unsigned char *span, size_t length, const GridSpec *grid, VolumeBlock *block) {
    if (!MpGetIntArray(span, length, "startIndex", block->start, 3) || !MpGetIntArray(span, length, "shape", block->shape, 3)) return false;
    for (int axis = 0; axis < 3; axis++) {
        if (block->start[axis] < 0 || block->shape[axis] < 1 || block->start[axis] > grid->shape[axis] - block->shape[axis]) return false;
    }
    return true;
}

static float *DecodeBlockArray(const unsigned char *span, size_t length, const char *key, const int64_t *shape, size_t dimensions, size_t voxels, size_t *compressedBytes, char *error, size_t errorCapacity) {
    const unsigned char *blobSpan;
    size_t blobLength;
    ArrayBlob blob;
    if (!MpFindSpan(span, length, key, &blobSpan, &blobLength) || !ParseBlob(blobSpan, blobLength, &blob, error, errorCapacity)) {
        SetError(error, errorCapacity, "a block has no '%s' array", key);
        return NULL;
    }
    if (strcmp(blob.dtype, "<f4") != 0 || blob.dimensions != dimensions) {
        SetError(error, errorCapacity, "a block array '%s' is not float32 with %zu dimensions", key, dimensions);
        return NULL;
    }
    for (size_t axis = 0; axis < dimensions; axis++) {
        if (blob.shape[axis] != (axis < 3 ? shape[axis] : 3)) {
            SetError(error, errorCapacity, "a block array '%s' does not match the block shape", key);
            return NULL;
        }
    }
    *compressedBytes += blob.dataLength;
    return (float *)BlobBytes(&blob, voxels * (dimensions == 4 ? 3 : 1) * sizeof(float), error, errorCapacity);
}

static bool MergeBlockSpan(const unsigned char *span, size_t length, Volume *volume, size_t *receivedBytes, char *error, size_t errorCapacity) {
    VolumeBlock block;
    memset(&block, 0, sizeof(block));
    if (!ReadBlockGeometry(span, length, &volume->grid, &block)) {
        SetError(error, errorCapacity, "a block does not fit in the grid");
        return false;
    }
    size_t voxels = (size_t)(block.shape[0] * block.shape[1] * block.shape[2]);
    block.tsdf = DecodeBlockArray(span, length, "tsdf", block.shape, 3, voxels, receivedBytes, error, errorCapacity);
    block.weight = block.tsdf != NULL ? DecodeBlockArray(span, length, "weight", block.shape, 3, voxels, receivedBytes, error, errorCapacity) : NULL;
    block.color = block.weight != NULL ? DecodeBlockArray(span, length, "color", block.shape, 4, voxels, receivedBytes, error, errorCapacity) : NULL;
    bool ok = block.color != NULL && VolumeMergeBlock(volume, &block);
    free(block.tsdf);
    free(block.weight);
    free(block.color);
    return ok;
}

bool ResultMergeInto(const ResultCollector *collector, Volume *volume, size_t *blockCount, size_t *receivedBytes, char *error, size_t errorCapacity) {
    *blockCount = 0;
    *receivedBytes = 0;
    for (int64_t part = 0; part < collector->parts; part++) {
        MpReader reader;
        size_t count;
        if (!MpOpenArray(collector->payloads[part], collector->sizes[part], "blocks", &reader, &count)) return false;
        for (size_t position = 0; position < count; position++) {
            const unsigned char *span;
            size_t length;
            if (!MpNextSpan(&reader, &span, &length) || !MergeBlockSpan(span, length, volume, receivedBytes, error, errorCapacity)) {
                if (error[0] == '\0') SetError(error, errorCapacity, "a block is malformed");
                return false;
            }
            (*blockCount)++;
        }
    }
    return true;
}
