/* astrea-fuse: single-node fusion. Preprocesses and integrates raw view files into one volume, with the same code as
 * the workers, and writes the volume as raw float32 arrays plus volume.json.
 *
 *   astrea-fuse --out DIR --origin X,Y,Z --voxel-mm V --shape NX,NY,NZ [--truncation-mm T] [--no-weights] [--no-bilinear]
 *               [--min-depth-mm V] [--max-depth-mm V] [--plate-margin-mm V] [--max-height-mm V] [--cylinder-radius-mm V]
 *               [--support-depth-mm V] [--min-support-pixels N] [--min-component-pixels N] [--min-incidence-cosine V]
 *               [--reference-depth-mm V] VIEW.avw...
 *
 * The raw formats are described in view-io.c. */
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fusion.h"

enum { OPT_ORIGIN = 256, OPT_SHAPE, OPT_VOXEL, OPT_TRUNCATION, OPT_NO_WEIGHTS, OPT_NO_BILINEAR, OPT_MIN_DEPTH, OPT_MAX_DEPTH, OPT_PLATE_MARGIN, OPT_MAX_HEIGHT, OPT_CYLINDER, OPT_SUPPORT_DEPTH, OPT_MIN_SUPPORT, OPT_MIN_COMPONENT, OPT_MIN_COSINE, OPT_REFERENCE, OPT_OUT };

static bool ParseTriple(const char *text, double out[3]) {
    return sscanf(text, "%lf,%lf,%lf", &out[0], &out[1], &out[2]) == 3;
}

static double Now(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec * 1e-9;
}

int main(int argc, char **argv) {
    static const struct option options[] = {{"out", 1, 0, OPT_OUT}, {"origin", 1, 0, OPT_ORIGIN}, {"shape", 1, 0, OPT_SHAPE}, {"voxel-mm", 1, 0, OPT_VOXEL}, {"truncation-mm", 1, 0, OPT_TRUNCATION},
                                            {"no-weights", 0, 0, OPT_NO_WEIGHTS}, {"no-bilinear", 0, 0, OPT_NO_BILINEAR}, {"min-depth-mm", 1, 0, OPT_MIN_DEPTH}, {"max-depth-mm", 1, 0, OPT_MAX_DEPTH},
                                            {"plate-margin-mm", 1, 0, OPT_PLATE_MARGIN}, {"max-height-mm", 1, 0, OPT_MAX_HEIGHT}, {"cylinder-radius-mm", 1, 0, OPT_CYLINDER},
                                            {"support-depth-mm", 1, 0, OPT_SUPPORT_DEPTH}, {"min-support-pixels", 1, 0, OPT_MIN_SUPPORT}, {"min-component-pixels", 1, 0, OPT_MIN_COMPONENT},
                                            {"min-incidence-cosine", 1, 0, OPT_MIN_COSINE}, {"reference-depth-mm", 1, 0, OPT_REFERENCE}, {0, 0, 0, 0}};
    GridSpec grid = {{0, 0, 0}, 0, {0, 0, 0}};
    PreprocessParams params = PreprocessDefaults();
    FusionSettings settings = FusionDefaults();
    const char *outDirectory = NULL;
    double shape[3] = {0, 0, 0};
    bool haveOrigin = false, haveShape = false;
    int option;
    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        switch (option) {
            case OPT_OUT: outDirectory = optarg; break;
            case OPT_ORIGIN: haveOrigin = ParseTriple(optarg, grid.originMm); break;
            case OPT_SHAPE: haveShape = ParseTriple(optarg, shape); break;
            case OPT_VOXEL: grid.voxelMm = atof(optarg); break;
            case OPT_TRUNCATION: settings.truncationMm = atof(optarg); break;
            case OPT_NO_WEIGHTS: settings.weights = false; break;
            case OPT_NO_BILINEAR: settings.bilinear = false; break;
            case OPT_MIN_DEPTH: params.minDepthMm = atof(optarg); break;
            case OPT_MAX_DEPTH: params.maxDepthMm = atof(optarg); break;
            case OPT_PLATE_MARGIN: params.plateMarginMm = atof(optarg); break;
            case OPT_MAX_HEIGHT: params.maxHeightMm = atof(optarg); break;
            case OPT_CYLINDER: params.cylinderRadiusMm = atof(optarg); break;
            case OPT_SUPPORT_DEPTH: params.supportDepthMm = atof(optarg); break;
            case OPT_MIN_SUPPORT: params.minSupportPixels = atoll(optarg); break;
            case OPT_MIN_COMPONENT: params.minComponentPixels = atoll(optarg); break;
            case OPT_MIN_COSINE: params.minIncidenceCosine = atof(optarg); break;
            case OPT_REFERENCE: params.referenceDepthMm = atof(optarg); break;
            default: return 2;
        }
    }
    int viewCount = argc - optind;
    if (outDirectory == NULL || !haveOrigin || !haveShape || grid.voxelMm <= 0 || viewCount < 1) {
        fprintf(stderr, "usage: %s --out DIR --origin X,Y,Z --voxel-mm V --shape NX,NY,NZ [options] VIEW.avw...\n", argv[0]);
        return 2;
    }
    for (int axis = 0; axis < 3; axis++) grid.shape[axis] = (int64_t)shape[axis];

    Volume volume;
    if (!VolumeInit(&volume, &grid, settings.truncationMm)) {
        fprintf(stderr, "astrea-fuse: cannot allocate a volume of %llu bytes\n", (unsigned long long)GridMemoryBytes(&grid));
        return 1;
    }
    uint32_t *indices = calloc((size_t)viewCount, sizeof(uint32_t));
    double *kept = calloc((size_t)viewCount, sizeof(double));
    char error[256];
    double started = Now();
    for (int position = 0; position < viewCount; position++) {
        View view;
        if (!ViewRead(argv[optind + position], &view, error, sizeof(error)) || !FuseView(&volume, &view, &params, &settings, &kept[position])) {
            fprintf(stderr, "astrea-fuse: %s\n", error);
            return 1;
        }
        indices[position] = view.index;
        ViewFree(&view);
    }
    double seconds = Now() - started;
    if (!VolumeWriteRaw(&volume, outDirectory, indices, kept, (size_t)viewCount, seconds, error, sizeof(error))) {
        fprintf(stderr, "astrea-fuse: %s\n", error);
        return 1;
    }
    VolumeFree(&volume);
    free(indices);
    free(kept);
    return 0;
}
