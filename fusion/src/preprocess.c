/* Per-view depth clean-up and per-pixel fusion weights.
 *
 * Every step looks at one view only and uses no randomness, so a view gives the same cleaned depth on any node and
 * the exact merge of partial volumes still equals single-node fusion. The plate is removed with the plane given by
 * the ArUco pose (z = 0 in the plate frame) instead of fitting one per view. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "fusion.h"

#define MM_PER_METRE 1000.0f
#define MAX_WEIGHT 4.0
#define MIN_NORMAL_SCALE 1e-12

static const int NEIGHBOUR_DY[8] = {-1, -1, -1, 0, 0, 1, 1, 1};
static const int NEIGHBOUR_DX[8] = {-1, 0, 1, -1, 1, -1, 0, 1};

static void ZeroOutsideDepthRange(float *depthMm, size_t count, const PreprocessParams *params) {
    float low = (float)params->minDepthMm, high = (float)params->maxDepthMm;
    for (size_t index = 0; index < count; index++) {
        if (depthMm[index] < low || depthMm[index] > high) depthMm[index] = 0.0f;
    }
}

/* Keeps only the pixels whose 3D point lies above the plate and inside the scan cylinder. */
static void CropToObjectVolume(float *depthMm, const View *view, const PreprocessParams *params) {
    const Intrinsics *k = &view->intrinsics;
    const double *r = view->rotation, *t = view->translationMm;
    for (int row = 0; row < view->height; row++) {
        for (int col = 0; col < view->width; col++) {
            float *pixel = &depthMm[(size_t)row * (size_t)view->width + (size_t)col];
            if (!(*pixel > 0)) continue;
            double z = (double)*pixel;
            double x = ((double)col - k->cx) * z / k->fx;
            double y = ((double)row - k->cy) * z / k->fy;
            double a0 = x - t[0], a1 = y - t[1], a2 = z - t[2];
            double plateX = a0 * r[0] + a1 * r[3] + a2 * r[6];
            double plateY = a0 * r[1] + a1 * r[4] + a2 * r[7];
            double plateZ = a0 * r[2] + a1 * r[5] + a2 * r[8];
            double radius = hypot(plateX, plateY);
            bool inside = plateZ >= params->plateMarginMm && plateZ <= params->maxHeightMm && radius <= params->cylinderRadiusMm;
            if (!inside) *pixel = 0.0f;
        }
    }
}

/* Drops flying pixels: those with fewer than `minSupportPixels` neighbours at a similar depth. */
static bool RemoveUnsupportedPixels(float *depthMm, int width, int height, double supportDepthMm, int64_t minSupportPixels) {
    float *source = malloc((size_t)width * (size_t)height * sizeof(float));
    if (source == NULL) return false;
    memcpy(source, depthMm, (size_t)width * (size_t)height * sizeof(float));
    float support = (float)supportDepthMm;
    for (int row = 0; row < height; row++) {
        for (int col = 0; col < width; col++) {
            size_t index = (size_t)row * (size_t)width + (size_t)col;
            float depth = source[index];
            if (depth == 0.0f) continue;
            int64_t supported = 0;
            for (int neighbour = 0; neighbour < 8; neighbour++) {
                int y = row + NEIGHBOUR_DY[neighbour], x = col + NEIGHBOUR_DX[neighbour];
                if (y < 0 || y >= height || x < 0 || x >= width) continue;
                float other = source[(size_t)y * (size_t)width + (size_t)x];
                if (other > 0 && fabsf(other - depth) <= support) supported++;
            }
            if (supported < minSupportPixels) depthMm[index] = 0.0f;
        }
    }
    free(source);
    return true;
}

static int32_t FindRoot(int32_t *parents, int32_t node) {
    while (parents[node] != node) {
        parents[node] = parents[parents[node]];
        node = parents[node];
    }
    return node;
}

static void Join(int32_t *parents, int32_t first, int32_t second) {
    int32_t a = FindRoot(parents, first), b = FindRoot(parents, second);
    if (a != b) parents[b > a ? b : a] = b > a ? a : b;
}

/* Drops the 8-connected groups of valid pixels smaller than `minPixels`. */
static bool RemoveSmallComponents(float *depthMm, int width, int height, int64_t minPixels) {
    size_t count = (size_t)width * (size_t)height;
    int32_t *parents = malloc(count * sizeof(int32_t));
    int32_t *areas = calloc(count, sizeof(int32_t));
    if (parents == NULL || areas == NULL) {
        free(parents);
        free(areas);
        return false;
    }
    for (size_t index = 0; index < count; index++) parents[index] = (int32_t)index;
    for (int row = 0; row < height; row++) {
        for (int col = 0; col < width; col++) {
            int32_t index = row * width + col;
            if (!(depthMm[index] > 0)) continue;
            if (col > 0 && depthMm[index - 1] > 0) Join(parents, index, index - 1);
            if (row > 0) {
                int32_t above = index - width;
                if (depthMm[above] > 0) Join(parents, index, above);
                if (col > 0 && depthMm[above - 1] > 0) Join(parents, index, above - 1);
                if (col + 1 < width && depthMm[above + 1] > 0) Join(parents, index, above + 1);
            }
        }
    }
    for (size_t index = 0; index < count; index++) {
        if (depthMm[index] > 0) areas[FindRoot(parents, (int32_t)index)]++;
    }
    for (size_t index = 0; index < count; index++) {
        if (depthMm[index] > 0 && areas[FindRoot(parents, (int32_t)index)] < minPixels) depthMm[index] = 0.0f;
    }
    free(parents);
    free(areas);
    return true;
}

float *DepthInMillimetres(const View *view) {
    size_t count = (size_t)view->width * (size_t)view->height;
    float *depthMm = malloc(count * sizeof(float));
    if (depthMm == NULL) return NULL;
    for (size_t index = 0; index < count; index++) depthMm[index] = view->depthM[index] * MM_PER_METRE;
    return depthMm;
}

float *PreprocessView(const View *view, const PreprocessParams *params) {
    size_t count = (size_t)view->width * (size_t)view->height;
    float *depthMm = DepthInMillimetres(view);
    if (depthMm == NULL) return NULL;
    ZeroOutsideDepthRange(depthMm, count, params);
    CropToObjectVolume(depthMm, view, params);
    if (!RemoveUnsupportedPixels(depthMm, view->width, view->height, params->supportDepthMm, params->minSupportPixels) ||
        !RemoveSmallComponents(depthMm, view->width, view->height, params->minComponentPixels)) {
        free(depthMm);
        return NULL;
    }
    return depthMm;
}

typedef struct {
    double x, y, z;
} Point3;

static Point3 PixelPoint(const float *depthMm, int width, int row, int col, const Intrinsics *k) {
    double depth = (double)depthMm[(size_t)row * (size_t)width + (size_t)col];
    Point3 point = {((double)col - k->cx) / k->fx * depth, ((double)row - k->cy) / k->fy * depth, depth};
    return point;
}

static bool OnOneSurface(const float *depthMm, int width, int row, int col, double supportDepthMm) {
    const float *centre = depthMm + (size_t)row * (size_t)width + (size_t)col;
    double samples[5] = {centre[0], centre[1], centre[-1], centre[width], centre[-width]};
    double low = samples[0], high = samples[0];
    for (int sample = 1; sample < 5; sample++) {
        if (samples[sample] < low) low = samples[sample];
        if (samples[sample] > high) high = samples[sample];
    }
    return low > 0 && high - low <= supportDepthMm;
}

/* Cosine of the incidence angle, or the minimum where there is no reliable normal (borders and depth jumps). */
static double IncidenceCosine(const float *depthMm, int width, int row, int col, const Intrinsics *k, const PreprocessParams *params) {
    if (!OnOneSurface(depthMm, width, row, col, params->supportDepthMm)) return params->minIncidenceCosine;
    Point3 right = PixelPoint(depthMm, width, row, col + 1, k), left = PixelPoint(depthMm, width, row, col - 1, k);
    Point3 down = PixelPoint(depthMm, width, row + 1, col, k), up = PixelPoint(depthMm, width, row - 1, col, k);
    Point3 ray = PixelPoint(depthMm, width, row, col, k);
    Point3 a = {right.x - left.x, right.y - left.y, right.z - left.z};
    Point3 b = {down.x - up.x, down.y - up.y, down.z - up.z};
    Point3 normal = {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
    double scale = sqrt(normal.x * normal.x + normal.y * normal.y + normal.z * normal.z) * sqrt(ray.x * ray.x + ray.y * ray.y + ray.z * ray.z);
    if (!(scale > 0)) return params->minIncidenceCosine;
    double measured = fabs(normal.x * ray.x + normal.y * ray.y + normal.z * ray.z) / fmax(scale, MIN_NORMAL_SCALE);
    return fmax(measured, params->minIncidenceCosine);
}

float *ComputeViewWeights(const float *cleanedDepthMm, int width, int height, const Intrinsics *intrinsics, const PreprocessParams *params) {
    float *weights = calloc((size_t)width * (size_t)height, sizeof(float));
    if (weights == NULL) return NULL;
    for (int row = 0; row < height; row++) {
        for (int col = 0; col < width; col++) {
            size_t index = (size_t)row * (size_t)width + (size_t)col;
            double depth = (double)cleanedDepthMm[index];
            if (!(depth > 0)) continue;
            bool interior = row >= 1 && row < height - 1 && col >= 1 && col < width - 1;
            double cosine = interior ? IncidenceCosine(cleanedDepthMm, width, row, col, intrinsics, params) : params->minIncidenceCosine;
            double ratio = params->referenceDepthMm / fmax(depth, 1.0);
            double weight = cosine * (ratio * ratio);
            weights[index] = (float)(weight < MAX_WEIGHT ? weight : MAX_WEIGHT);
        }
    }
    return weights;
}

double KeptPercent(const View *view, const float *cleanedDepthMm) {
    size_t count = (size_t)view->width * (size_t)view->height;
    int64_t valid = 0, kept = 0;
    for (size_t index = 0; index < count; index++) {
        if (view->depthM[index] > 0) valid++;
        if (cleanedDepthMm[index] > 0) kept++;
    }
    return valid > 0 ? 100.0 * (double)kept / (double)valid : 0.0;
}
