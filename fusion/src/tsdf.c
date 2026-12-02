/* Truncated signed distance volume: allocation, integration of one view and exact merge of blocks.
 *
 * Intermediate values are float64 and only the stored arrays are float32, in the same places as the reference
 * implementation this was ported from, so a partial volume does not depend on the node that computed it. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "fusion.h"

#define MIN_CAMERA_Z_MM 1.0
#define PLATE_CLEARANCE_MM 10.0
#define GRID_SIZE_EPSILON 1e-9

PreprocessParams PreprocessDefaults(void) {
    PreprocessParams params = {200.0, 500.0, 4.0, 230.0, 100.0, 8.0, 3, 30, 0.1, 300.0};
    return params;
}

FusionSettings FusionDefaults(void) {
    FusionSettings settings = {DEFAULT_TRUNCATION_MM, true, true, true};
    return settings;
}

int64_t GridVoxelCount(const GridSpec *grid) {
    return grid->shape[0] * grid->shape[1] * grid->shape[2];
}

uint64_t GridMemoryBytes(const GridSpec *grid) {
    uint64_t total = BYTES_PER_VOXEL;
    for (int axis = 0; axis < 3; axis++) {
        if (grid->shape[axis] < 1) return UINT64_MAX;
        if ((uint64_t)grid->shape[axis] > UINT64_MAX / total) return UINT64_MAX;
        total *= (uint64_t)grid->shape[axis];
    }
    return total;
}

GridSpec GridCube(double sideMm, double voxelMm) {
    GridSpec grid;
    int64_t count = (int64_t)ceil(sideMm / voxelMm - GRID_SIZE_EPSILON);
    double half = voxelMm / 2;
    grid.originMm[0] = -sideMm / 2 + half;
    grid.originMm[1] = -sideMm / 2 + half;
    grid.originMm[2] = -PLATE_CLEARANCE_MM + half;
    grid.voxelMm = voxelMm;
    for (int axis = 0; axis < 3; axis++) grid.shape[axis] = count;
    return grid;
}

void ViewFree(View *view) {
    free(view->rgb);
    free(view->depthM);
    view->rgb = NULL;
    view->depthM = NULL;
}

int64_t VolumeIndex(const GridSpec *grid, int64_t ix, int64_t iy, int64_t iz) {
    return (ix * grid->shape[1] + iy) * grid->shape[2] + iz;
}

bool VolumeInit(Volume *volume, const GridSpec *grid, double truncationMm) {
    memset(volume, 0, sizeof(*volume));
    if (GridMemoryBytes(grid) == UINT64_MAX || grid->voxelMm <= 0) return false;
    int64_t count = GridVoxelCount(grid);
    volume->grid = *grid;
    volume->truncationMm = truncationMm;
    volume->tsdf = malloc((size_t)count * sizeof(float));
    volume->weight = calloc((size_t)count, sizeof(float));
    volume->color = calloc((size_t)count * 3, sizeof(float));
    if (volume->tsdf == NULL || volume->weight == NULL || volume->color == NULL) {
        VolumeFree(volume);
        return false;
    }
    for (int64_t index = 0; index < count; index++) volume->tsdf[index] = 1.0f;
    return true;
}

void VolumeFree(Volume *volume) {
    free(volume->tsdf);
    free(volume->weight);
    free(volume->color);
    memset(volume, 0, sizeof(*volume));
}

typedef struct {
    const float *depthMm;
    const float *weights;
    const uint8_t *rgb;
    const Intrinsics *k;
    int width, height;
    bool bilinear;
    double truncationMm;
    float truncationF;
    double minDepthMm, maxDepthMm;
} Sampler;

/* Interpolated depth where the four pixels around (u, v) lie on one surface, as the reference does with nested
 * lerps; the corner differences are float32 and everything else float64. */
static bool BilinearDepth(const Sampler *s, double u, double v, double *depth) {
    double fu0 = floor(u), fv0 = floor(v);
    if (!(fu0 >= 0 && fu0 + 1 < s->width && fv0 >= 0 && fv0 + 1 < s->height)) return false;
    int64_t u0 = (int64_t)fu0, v0 = (int64_t)fv0;
    const float *row0 = s->depthMm + v0 * s->width + u0;
    const float *row1 = row0 + s->width;
    float c0 = row0[0], c1 = row0[1], c2 = row1[0], c3 = row1[1];
    float low = fminf(fminf(c0, c1), fminf(c2, c3));
    float high = fmaxf(fmaxf(c0, c1), fmaxf(c2, c3));
    if (!(low > 0) || !((float)(high - low) <= s->truncationF)) return false;
    double fu = u - (double)u0, fv = v - (double)v0;
    double top = (double)c0 + fu * (double)(float)(c1 - c0);
    double bottom = (double)c2 + fu * (double)(float)(c3 - c2);
    *depth = top + fv * (bottom - top);
    return true;
}

static double ClampDouble(double value, double low, double high) {
    return value < low ? low : (value > high ? high : value);
}

static void SampleColor(const Sampler *s, double u, double v, bool bilinear, double out[3]) {
    int width = s->width, height = s->height;
    int64_t nearestCol = (int64_t)ClampDouble(rint(u), 0, width - 1);
    int64_t nearestRow = (int64_t)ClampDouble(rint(v), 0, height - 1);
    const uint8_t *pixel = s->rgb + (nearestRow * width + nearestCol) * 3;
    for (int channel = 0; channel < 3; channel++) out[channel] = pixel[channel];
    if (!bilinear) return;
    double uu = ClampDouble(u, 0, width - 1), vv = ClampDouble(v, 0, height - 1);
    int64_t u0 = (int64_t)floor(uu), v0 = (int64_t)floor(vv);
    int64_t u1 = u0 + 1 < width - 1 ? u0 + 1 : width - 1;
    int64_t v1 = v0 + 1 < height - 1 ? v0 + 1 : height - 1;
    double fu = uu - (double)u0, fv = vv - (double)v0;
    const uint8_t *topLeft = s->rgb + (v0 * width + u0) * 3, *topRight = s->rgb + (v0 * width + u1) * 3;
    const uint8_t *bottomLeft = s->rgb + (v1 * width + u0) * 3, *bottomRight = s->rgb + (v1 * width + u1) * 3;
    for (int channel = 0; channel < 3; channel++) {
        double top = (double)topLeft[channel] + fu * ((double)topRight[channel] - (double)topLeft[channel]);
        double bottom = (double)bottomLeft[channel] + fu * ((double)bottomRight[channel] - (double)bottomLeft[channel]);
        out[channel] = top + fv * (bottom - top);
    }
}

static void IntegrateVoxel(Volume *volume, const Sampler *s, int64_t index, double xc, double yc, double zc) {
    if (!(zc > MIN_CAMERA_Z_MM)) return;
    const Intrinsics *k = s->k;
    double u = k->fx * xc / zc + k->cx;
    double v = k->fy * yc / zc + k->cy;
    double col = rint(u), row = rint(v);
    if (!(col >= 0 && col < s->width && row >= 0 && row < s->height)) return;
    int64_t pixel = (int64_t)row * s->width + (int64_t)col;
    double measured = (double)s->depthMm[pixel];
    bool coherent = false;
    if (s->bilinear) coherent = BilinearDepth(s, u, v, &measured);
    double distance = measured - zc;
    if (!(measured > 0 && measured >= s->minDepthMm && measured <= s->maxDepthMm && distance >= -s->truncationMm)) return;
    double obsWeight = 1.0;
    if (s->weights != NULL) {
        obsWeight = (double)s->weights[pixel];
        if (!(obsWeight > 0)) return;
    }
    double observation = distance / s->truncationMm;
    if (observation > 1.0) observation = 1.0;
    double oldWeight = (double)volume->weight[index];
    double newWeight = oldWeight + obsWeight;
    volume->tsdf[index] = (float)((oldWeight * (double)volume->tsdf[index] + obsWeight * observation) / newWeight);
    if (s->rgb != NULL) {
        double sampled[3];
        SampleColor(s, u, v, coherent, sampled);
        float *color = volume->color + index * 3;
        for (int channel = 0; channel < 3; channel++) color[channel] = (float)((oldWeight * (double)color[channel] + obsWeight * sampled[channel]) / newWeight);
    }
    volume->weight[index] = (float)newWeight;
}

void VolumeIntegrate(Volume *volume, const float *depthMm, const float *weights, const View *view, bool bilinear, double minDepthMm, double maxDepthMm) {
    Sampler sampler = {depthMm, weights, view->rgb, &view->intrinsics, view->width, view->height, bilinear, volume->truncationMm, (float)volume->truncationMm, minDepthMm, maxDepthMm};
    const GridSpec *grid = &volume->grid;
    const double *r = view->rotation, *t = view->translationMm;
    for (int64_t ix = 0; ix < grid->shape[0]; ix++) {
        double x = grid->originMm[0] + grid->voxelMm * (double)ix;
        for (int64_t iy = 0; iy < grid->shape[1]; iy++) {
            double y = grid->originMm[1] + grid->voxelMm * (double)iy;
            double xBase = r[0] * x + r[1] * y, yBase = r[3] * x + r[4] * y, zBase = r[6] * x + r[7] * y;
            int64_t rowStart = VolumeIndex(grid, ix, iy, 0);
            for (int64_t iz = 0; iz < grid->shape[2]; iz++) {
                double z = grid->originMm[2] + grid->voxelMm * (double)iz;
                IntegrateVoxel(volume, &sampler, rowStart + iz, xBase + r[2] * z + t[0], yBase + r[5] * z + t[1], zBase + r[8] * z + t[2]);
            }
        }
    }
}

bool FuseView(Volume *volume, const View *view, const PreprocessParams *params, const FusionSettings *settings, double *keptPercent) {
    float *cleaned = settings->preprocess ? PreprocessView(view, params) : DepthInMillimetres(view);
    if (cleaned == NULL) return false;
    float *weights = NULL;
    if (settings->weights) {
        weights = ComputeViewWeights(cleaned, view->width, view->height, &view->intrinsics, params);
        if (weights == NULL) {
            free(cleaned);
            return false;
        }
    }
    VolumeIntegrate(volume, cleaned, weights, view, settings->bilinear, 0.0, INFINITY);
    if (keptPercent != NULL) *keptPercent = KeptPercent(view, cleaned);
    free(cleaned);
    free(weights);
    return true;
}

bool FuseViews(Volume *volume, const View *views, size_t count, const PreprocessParams *params, const FusionSettings *settings, double *keptPercent) {
    for (size_t position = 0; position < count; position++) {
        if (!FuseView(volume, &views[position], params, settings, keptPercent != NULL ? &keptPercent[position] : NULL)) return false;
    }
    return true;
}

static float *CopyTile(const float *source, const GridSpec *grid, const int64_t start[3], const int64_t shape[3], int components) {
    float *tile = malloc((size_t)(shape[0] * shape[1] * shape[2]) * (size_t)components * sizeof(float));
    if (tile == NULL) return NULL;
    float *out = tile;
    for (int64_t ix = 0; ix < shape[0]; ix++) {
        for (int64_t iy = 0; iy < shape[1]; iy++) {
            const float *row = source + VolumeIndex(grid, start[0] + ix, start[1] + iy, start[2]) * components;
            memcpy(out, row, (size_t)shape[2] * (size_t)components * sizeof(float));
            out += shape[2] * components;
        }
    }
    return tile;
}

static bool TileHasWeight(const Volume *volume, const int64_t start[3], const int64_t shape[3]) {
    for (int64_t ix = 0; ix < shape[0]; ix++) {
        for (int64_t iy = 0; iy < shape[1]; iy++) {
            const float *row = volume->weight + VolumeIndex(&volume->grid, start[0] + ix, start[1] + iy, start[2]);
            for (int64_t iz = 0; iz < shape[2]; iz++) {
                if (row[iz] != 0.0f) return true;
            }
        }
    }
    return false;
}

static int64_t Min64(int64_t a, int64_t b) {
    return a < b ? a : b;
}

bool VolumeForEachBlock(const Volume *volume, int tileVoxels, BlockVisitor visit, void *user) {
    if (tileVoxels < 1) return false;
    const GridSpec *grid = &volume->grid;
    for (int64_t x = 0; x < grid->shape[0]; x += tileVoxels) {
        for (int64_t y = 0; y < grid->shape[1]; y += tileVoxels) {
            for (int64_t z = 0; z < grid->shape[2]; z += tileVoxels) {
                int64_t start[3] = {x, y, z};
                int64_t shape[3] = {Min64(tileVoxels, grid->shape[0] - x), Min64(tileVoxels, grid->shape[1] - y), Min64(tileVoxels, grid->shape[2] - z)};
                if (!TileHasWeight(volume, start, shape)) continue;
                VolumeBlock block = {{x, y, z}, {shape[0], shape[1], shape[2]}, NULL, NULL, NULL};
                block.tsdf = CopyTile(volume->tsdf, grid, start, shape, 1);
                block.weight = CopyTile(volume->weight, grid, start, shape, 1);
                block.color = CopyTile(volume->color, grid, start, shape, 3);
                bool ok = block.tsdf != NULL && block.weight != NULL && block.color != NULL && visit(&block, user);
                free(block.tsdf);
                free(block.weight);
                free(block.color);
                if (!ok) return false;
            }
        }
    }
    return true;
}

static bool BlockFits(const Volume *volume, const VolumeBlock *block) {
    for (int axis = 0; axis < 3; axis++) {
        if (block->start[axis] < 0 || block->shape[axis] < 1 || block->start[axis] > volume->grid.shape[axis] - block->shape[axis]) return false;
    }
    return true;
}

bool VolumeMergeBlock(Volume *volume, const VolumeBlock *block) {
    if (!BlockFits(volume, block)) return false;
    const GridSpec *grid = &volume->grid;
    int64_t position = 0;
    for (int64_t ix = 0; ix < block->shape[0]; ix++) {
        for (int64_t iy = 0; iy < block->shape[1]; iy++) {
            int64_t base = VolumeIndex(grid, block->start[0] + ix, block->start[1] + iy, block->start[2]);
            for (int64_t iz = 0; iz < block->shape[2]; iz++, position++) {
                int64_t index = base + iz;
                double weightHere = (double)volume->weight[index], weightThere = (double)block->weight[position];
                double total = weightHere + weightThere;
                bool observed = total > 0;
                double safeTotal = observed ? total : 1.0;
                if (observed) volume->tsdf[index] = (float)((weightHere * (double)volume->tsdf[index] + weightThere * (double)block->tsdf[position]) / safeTotal);
                for (int channel = 0; channel < 3; channel++) {
                    volume->color[index * 3 + channel] = (float)((weightHere * (double)volume->color[index * 3 + channel] + weightThere * (double)block->color[position * 3 + channel]) / safeTotal);
                }
                volume->weight[index] = (float)total;
            }
        }
    }
    return true;
}
