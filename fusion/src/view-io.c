/* Raw files exchanged between the Python capture side and the C fusion programs.
 *
 * View file `.avw`, little endian:
 *   char magic[4] = "AVW1"; u32 index, width, height, intrinsicsWidth, intrinsicsHeight;
 *   f64 fx, fy, cx, cy; f64 rotation[9] (row-major, plate to camera); f64 translationMm[3];
 *   u8 rgb[height][width][3]; f32 depthM[height][width].
 * Volume directory: tsdf.f32, weight.f32 and color.f32 (C order [ix][iy][iz](,3)) and volume.json. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fusion.h"

#define VIEW_MAGIC "AVW1"
#define VIEW_HEADER_DOUBLES (4 + 9 + 3)

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "the raw formats are little endian and are read without conversion"
#endif

static void SetError(char *error, size_t capacity, const char *format, const char *detail) {
    if (error != NULL && capacity > 0) snprintf(error, capacity, format, detail);
}

bool ViewRead(const char *path, View *view, char *error, size_t errorCapacity) {
    memset(view, 0, sizeof(*view));
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        SetError(error, errorCapacity, "cannot open %s", path);
        return false;
    }
    char magic[4];
    uint32_t header[5];
    double numbers[VIEW_HEADER_DOUBLES];
    bool ok = fread(magic, 1, 4, file) == 4 && memcmp(magic, VIEW_MAGIC, 4) == 0 && fread(header, sizeof(uint32_t), 5, file) == 5 &&
              fread(numbers, sizeof(double), VIEW_HEADER_DOUBLES, file) == VIEW_HEADER_DOUBLES;
    if (!ok || header[1] == 0 || header[2] == 0 || (uint64_t)header[1] * header[2] > MAX_VIEW_PIXELS) {
        fclose(file);
        SetError(error, errorCapacity, "%s is not a valid view file", path);
        return false;
    }
    size_t pixels = (size_t)header[1] * header[2];
    view->index = header[0];
    view->width = (int)header[1];
    view->height = (int)header[2];
    view->intrinsics = (Intrinsics){numbers[0], numbers[1], numbers[2], numbers[3], (int)header[3], (int)header[4]};
    memcpy(view->rotation, numbers + 4, sizeof(view->rotation));
    memcpy(view->translationMm, numbers + 13, sizeof(view->translationMm));
    view->rgb = malloc(pixels * 3);
    view->depthM = malloc(pixels * sizeof(float));
    ok = view->rgb != NULL && view->depthM != NULL && fread(view->rgb, 1, pixels * 3, file) == pixels * 3 && fread(view->depthM, sizeof(float), pixels, file) == pixels;
    fclose(file);
    if (!ok) {
        ViewFree(view);
        SetError(error, errorCapacity, "%s is truncated", path);
        return false;
    }
    return true;
}

static bool WriteArray(const char *directory, const char *name, const float *data, size_t count) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", directory, name);
    FILE *file = fopen(path, "wb");
    if (file == NULL) return false;
    bool ok = fwrite(data, sizeof(float), count, file) == count;
    return fclose(file) == 0 && ok;
}

static bool WriteDescription(const Volume *volume, const char *directory, const uint32_t *viewIndices, const double *keptPercent, size_t viewCount, double fusionSeconds) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/volume.json", directory);
    FILE *file = fopen(path, "w");
    if (file == NULL) return false;
    const GridSpec *grid = &volume->grid;
    fprintf(file, "{\"originMm\": [%.17g, %.17g, %.17g], \"voxelMm\": %.17g, \"shape\": [%lld, %lld, %lld], \"truncationMm\": %.17g, \"fusionSeconds\": %.6f, \"viewIndices\": [",
            grid->originMm[0], grid->originMm[1], grid->originMm[2], grid->voxelMm, (long long)grid->shape[0], (long long)grid->shape[1], (long long)grid->shape[2], volume->truncationMm, fusionSeconds);
    for (size_t position = 0; position < viewCount; position++) fprintf(file, "%s%u", position > 0 ? ", " : "", viewIndices[position]);
    fprintf(file, "], \"keptPercent\": [");
    for (size_t position = 0; position < viewCount; position++) fprintf(file, "%s%.17g", position > 0 ? ", " : "", keptPercent[position]);
    fprintf(file, "]}\n");
    return fclose(file) == 0;
}

bool VolumeWriteRaw(const Volume *volume, const char *directory, const uint32_t *viewIndices, const double *keptPercent, size_t viewCount, double fusionSeconds, char *error, size_t errorCapacity) {
    size_t count = (size_t)GridVoxelCount(&volume->grid);
    bool ok = WriteArray(directory, "tsdf.f32", volume->tsdf, count) && WriteArray(directory, "weight.f32", volume->weight, count) &&
              WriteArray(directory, "color.f32", volume->color, count * 3) && WriteDescription(volume, directory, viewIndices, keptPercent, viewCount, fusionSeconds);
    if (!ok) SetError(error, errorCapacity, "cannot write the volume into %s", directory);
    return ok;
}
