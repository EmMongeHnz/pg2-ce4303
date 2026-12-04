/* astrea-fuse: single-node fusion. Preprocesses and integrates raw view files into one volume, with the same code as
 * the workers, and writes the volume as raw float32 arrays plus volume.json.
 *
 *   astrea-fuse [--out DIR] [--clean-out DIR] [--weights-out DIR] <grid and fusion options> VIEW.avw...
 *
 * `--clean-out` and `--weights-out` write, for the view in position N of the command line, the cleaned depth in
 * millimetres (`N.depth.f32`) and the per-pixel fusion weights (`N.weights.f32`), float32 and height x width, so the
 * Python side can use the same preprocessing as the workers (pose refinement, grid fitting) without a second
 * implementation. Without `--out` no volume is built. The raw formats are described in view-io.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fusion-cli.h"

#define OPT_OUT 'o'
#define OPT_CLEAN_OUT 'c'
#define OPT_WEIGHTS_OUT 'w'

static double Now(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec * 1e-9;
}

static void Usage(const char *program) {
    fprintf(stderr, "usage: %s [--out DIR] [--clean-out DIR] [--weights-out DIR] %s VIEW.avw...\n", program, FUSION_USAGE);
}

typedef struct {
    const char *volumeDirectory;
    const char *cleanDirectory;
    const char *weightsDirectory;
} Outputs;

static bool WriteFloats(const char *directory, size_t position, const char *suffix, const float *data, size_t count) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/%zu.%s.f32", directory, position, suffix);
    FILE *file = fopen(path, "wb");
    if (file == NULL) return false;
    bool ok = fwrite(data, sizeof(float), count, file) == count;
    return fclose(file) == 0 && ok;
}

static bool WriteDiagnostics(const FusionCli *cli, const Outputs *outputs, const View *view, size_t position) {
    size_t pixels = (size_t)view->width * (size_t)view->height;
    float *cleaned = PreprocessView(view, &cli->params);
    float *weights = cleaned != NULL && outputs->weightsDirectory != NULL ? ComputeViewWeights(cleaned, view->width, view->height, &view->intrinsics, &cli->params) : NULL;
    bool ok = cleaned != NULL && (outputs->cleanDirectory == NULL || WriteFloats(outputs->cleanDirectory, position, "depth", cleaned, pixels)) &&
              (outputs->weightsDirectory == NULL || (weights != NULL && WriteFloats(outputs->weightsDirectory, position, "weights", weights, pixels)));
    free(cleaned);
    free(weights);
    return ok;
}

static bool FuseFiles(const FusionCli *cli, const Outputs *outputs, char **paths, int count, Volume *volume, uint32_t *indices, double *kept, char *error, size_t errorCapacity) {
    for (int position = 0; position < count; position++) {
        View view;
        if (!ViewRead(paths[position], &view, error, errorCapacity)) return false;
        indices[position] = view.index;
        bool fused = (outputs->cleanDirectory == NULL && outputs->weightsDirectory == NULL) || WriteDiagnostics(cli, outputs, &view, (size_t)position);
        fused = fused && (outputs->volumeDirectory == NULL || FuseView(volume, &view, &cli->params, &cli->settings, &kept[position]));
        ViewFree(&view);
        if (!fused) {
            snprintf(error, errorCapacity, "cannot preprocess %s", paths[position]);
            return false;
        }
    }
    return true;
}

int main(int argc, char **argv) {
    static const struct option options[] = {{"out", 1, 0, OPT_OUT}, {"clean-out", 1, 0, OPT_CLEAN_OUT}, {"weights-out", 1, 0, OPT_WEIGHTS_OUT}, FUSION_LONG_OPTIONS, {0, 0, 0, 0}};
    FusionCli cli;
    FusionCliInit(&cli);
    Outputs outputs = {NULL, NULL, NULL};
    int option;
    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        if (option == OPT_OUT) outputs.volumeDirectory = optarg;
        else if (option == OPT_CLEAN_OUT) outputs.cleanDirectory = optarg;
        else if (option == OPT_WEIGHTS_OUT) outputs.weightsDirectory = optarg;
        else if (!FusionCliHandle(&cli, option, optarg)) {
            Usage(argv[0]);
            return 2;
        }
    }
    int viewCount = argc - optind;
    bool anyOutput = outputs.volumeDirectory != NULL || outputs.cleanDirectory != NULL || outputs.weightsDirectory != NULL;
    bool needsGrid = outputs.volumeDirectory != NULL;
    if (!anyOutput || viewCount < 1 || (needsGrid && !FusionCliComplete(&cli))) {
        Usage(argv[0]);
        return 2;
    }
    Volume volume;
    memset(&volume, 0, sizeof(volume));
    if (needsGrid && !VolumeInit(&volume, &cli.grid, cli.settings.truncationMm)) {
        fprintf(stderr, "astrea-fuse: cannot allocate a volume of %llu bytes\n", (unsigned long long)GridMemoryBytes(&cli.grid));
        return 1;
    }
    uint32_t *indices = calloc((size_t)viewCount, sizeof(uint32_t));
    double *kept = calloc((size_t)viewCount, sizeof(double));
    char error[256] = "";
    double started = Now();
    bool ok = indices != NULL && kept != NULL && FuseFiles(&cli, &outputs, argv + optind, viewCount, &volume, indices, kept, error, sizeof(error)) &&
              (!needsGrid || VolumeWriteRaw(&volume, outputs.volumeDirectory, indices, kept, (size_t)viewCount, Now() - started, error, sizeof(error)));
    if (!ok) fprintf(stderr, "astrea-fuse: %s\n", error[0] != '\0' ? error : "out of memory");
    VolumeFree(&volume);
    free(indices);
    free(kept);
    return ok ? 0 : 1;
}
