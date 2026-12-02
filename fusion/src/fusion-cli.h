/* Command line options shared by the programs that fuse views (`astrea-fuse`, `astrea-dispatch`): the grid, the
 * truncation, the fusion switches and the preprocessing parameters. */
#ifndef ASTREA_FUSION_CLI_H
#define ASTREA_FUSION_CLI_H

#include <getopt.h>
#include <stdbool.h>

#include "fusion.h"

typedef struct {
    GridSpec grid;
    double shape[3];
    bool haveOrigin;
    bool haveShape;
    PreprocessParams params;
    FusionSettings settings;
} FusionCli;

enum {
    FUSION_OPT_ORIGIN = 1000,
    FUSION_OPT_SHAPE,
    FUSION_OPT_VOXEL,
    FUSION_OPT_TRUNCATION,
    FUSION_OPT_NO_WEIGHTS,
    FUSION_OPT_NO_BILINEAR,
    FUSION_OPT_MIN_DEPTH,
    FUSION_OPT_MAX_DEPTH,
    FUSION_OPT_PLATE_MARGIN,
    FUSION_OPT_MAX_HEIGHT,
    FUSION_OPT_CYLINDER,
    FUSION_OPT_SUPPORT_DEPTH,
    FUSION_OPT_MIN_SUPPORT,
    FUSION_OPT_MIN_COMPONENT,
    FUSION_OPT_MIN_COSINE,
    FUSION_OPT_REFERENCE,
    FUSION_OPT_NO_PREPROCESS,
};

#define FUSION_LONG_OPTIONS \
    {"origin", 1, 0, FUSION_OPT_ORIGIN}, {"shape", 1, 0, FUSION_OPT_SHAPE}, {"voxel-mm", 1, 0, FUSION_OPT_VOXEL}, {"truncation-mm", 1, 0, FUSION_OPT_TRUNCATION}, \
    {"no-weights", 0, 0, FUSION_OPT_NO_WEIGHTS}, {"no-bilinear", 0, 0, FUSION_OPT_NO_BILINEAR}, {"min-depth-mm", 1, 0, FUSION_OPT_MIN_DEPTH}, {"max-depth-mm", 1, 0, FUSION_OPT_MAX_DEPTH}, \
    {"plate-margin-mm", 1, 0, FUSION_OPT_PLATE_MARGIN}, {"max-height-mm", 1, 0, FUSION_OPT_MAX_HEIGHT}, {"cylinder-radius-mm", 1, 0, FUSION_OPT_CYLINDER}, \
    {"support-depth-mm", 1, 0, FUSION_OPT_SUPPORT_DEPTH}, {"min-support-pixels", 1, 0, FUSION_OPT_MIN_SUPPORT}, {"min-component-pixels", 1, 0, FUSION_OPT_MIN_COMPONENT}, \
    {"min-incidence-cosine", 1, 0, FUSION_OPT_MIN_COSINE}, {"reference-depth-mm", 1, 0, FUSION_OPT_REFERENCE}, {"no-preprocess", 0, 0, FUSION_OPT_NO_PREPROCESS}

#define FUSION_USAGE \
    "--origin X,Y,Z --voxel-mm V --shape NX,NY,NZ [--truncation-mm T] [--no-weights] [--no-bilinear] [--min-depth-mm V] [--max-depth-mm V] [--plate-margin-mm V]\n" \
    "       [--max-height-mm V] [--cylinder-radius-mm V] [--support-depth-mm V] [--min-support-pixels N] [--min-component-pixels N] [--min-incidence-cosine V] [--reference-depth-mm V]"

void FusionCliInit(FusionCli *cli);
/* True when `option` is one of FUSION_LONG_OPTIONS and was applied. */
bool FusionCliHandle(FusionCli *cli, int option, const char *argument);
/* Checks that the grid is complete and fills its shape. */
bool FusionCliComplete(FusionCli *cli);

#endif
