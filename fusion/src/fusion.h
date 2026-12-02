/* Per-view depth clean-up, per-pixel weights and TSDF integration on a fixed common voxel grid, in C.
 *
 * This is the numeric core shared by the worker (distributed fusion) and by `astrea-fuse` (single-node fusion), so
 * both fuse a view the same way. Depth is in millimetres inside the library, volumes are indexed [ix][iy][iz] in C
 * order and voxel (i, j, k) is centred at `originMm + voxelMm * (i, j, k)` in the plate frame (millimetres, z up).
 * Every observation adds its weight to a running weighted average and the weight is never capped, so volumes built
 * from disjoint sets of views merge exactly with `VolumeMergeBlock`.
 *
 * The code must be compiled with -ffp-contract=off and without -ffast-math: workers of different architectures have
 * to produce the same partial volumes. */
#ifndef ASTREA_FUSION_H
#define ASTREA_FUSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BYTES_PER_VOXEL (4 + 4 + 12)
#define DEFAULT_TILE_VOXELS 32
#define DEFAULT_TRUNCATION_MM 5.2
#define MAX_VIEW_PIXELS (16u * 1024u * 1024u)

typedef struct {
    double fx, fy, cx, cy;
    int width, height;
} Intrinsics;

typedef struct {
    double originMm[3];
    double voxelMm;
    int64_t shape[3];
} GridSpec;

typedef struct {
    double minDepthMm;
    double maxDepthMm;
    double plateMarginMm;
    double maxHeightMm;
    double cylinderRadiusMm;
    double supportDepthMm;
    int64_t minSupportPixels;
    int64_t minComponentPixels;
    double minIncidenceCosine;
    double referenceDepthMm;
} PreprocessParams;

/* `preprocess` is false only for tests that integrate a depth map as it is (converted to millimetres, nothing removed);
 * the workers always preprocess. */
typedef struct {
    double truncationMm;
    bool weights;
    bool bilinear;
    bool preprocess;
} FusionSettings;

/* `xCamera = rotation * xPlate + translationMm`, rotation row-major. `depthM` is metres, 0 meaning no measurement;
 * `rgb` is height x width x 3 and both arrays have the dimensions `width` x `height`. */
typedef struct {
    uint32_t index;
    Intrinsics intrinsics;
    double rotation[9];
    double translationMm[3];
    int width, height;
    uint8_t *rgb;
    float *depthM;
} View;

typedef struct {
    GridSpec grid;
    double truncationMm;
    float *tsdf;
    float *weight;
    float *color;
} Volume;

/* A box of voxels at `start`; the three arrays are contiguous in C order over `shape`. */
typedef struct {
    int64_t start[3];
    int64_t shape[3];
    float *tsdf;
    float *weight;
    float *color;
} VolumeBlock;

PreprocessParams PreprocessDefaults(void);
FusionSettings FusionDefaults(void);

int64_t GridVoxelCount(const GridSpec *grid);
/* Bytes of the volume, or UINT64_MAX when the shape overflows. */
uint64_t GridMemoryBytes(const GridSpec *grid);
GridSpec GridCube(double sideMm, double voxelMm);

void ViewFree(View *view);

bool VolumeInit(Volume *volume, const GridSpec *grid, double truncationMm);
void VolumeFree(Volume *volume);
int64_t VolumeIndex(const GridSpec *grid, int64_t ix, int64_t iy, int64_t iz);

/* Cleaned depth in millimetres with 0 where a pixel was removed (width * height floats, caller frees). */
float *PreprocessView(const View *view, const PreprocessParams *params);
/* The depth converted to millimetres with nothing removed (width * height floats, caller frees). */
float *DepthInMillimetres(const View *view);
/* Per-pixel fusion weight of the cleaned depth (width * height floats, caller frees). */
float *ComputeViewWeights(const float *cleanedDepthMm, int width, int height, const Intrinsics *intrinsics, const PreprocessParams *params);
double KeptPercent(const View *view, const float *cleanedDepthMm);

/* Fuses one view. `weights` may be NULL (every observation weighs 1). */
void VolumeIntegrate(Volume *volume, const float *depthMm, const float *weights, const View *view, bool bilinear, double minDepthMm, double maxDepthMm);

/* Preprocesses and integrates one view; `keptPercent` receives the share of its depth that survived the clean-up. */
bool FuseView(Volume *volume, const View *view, const PreprocessParams *params, const FusionSettings *settings, double *keptPercent);

/* The same for `count` views; `keptPercent` receives one value per view. */
bool FuseViews(Volume *volume, const View *views, size_t count, const PreprocessParams *params, const FusionSettings *settings, double *keptPercent);

/* Raw view file read by `astrea-fuse` and written by the Python capture side (layout in view-io.c). */
bool ViewRead(const char *path, View *view, char *error, size_t errorCapacity);
/* Raw volume: tsdf.f32, weight.f32 and color.f32 plus volume.json in `directory`. */
bool VolumeWriteRaw(const Volume *volume, const char *directory, const uint32_t *viewIndices, const double *keptPercent, size_t viewCount, double fusionSeconds, char *error, size_t errorCapacity);

/* Calls `visit` with a block for every tile of `tileVoxels` that holds some weight; the block is a copy that the
 * callee owns until it returns. */
typedef bool (*BlockVisitor)(const VolumeBlock *block, void *user);
bool VolumeForEachBlock(const Volume *volume, int tileVoxels, BlockVisitor visit, void *user);

/* Exact weighted average of `block` into `volume`; false when the block does not fit in the grid. */
bool VolumeMergeBlock(Volume *volume, const VolumeBlock *block);

#endif
