#include "fusion-cli.h"

#include <stdio.h>
#include <stdlib.h>

void FusionCliInit(FusionCli *cli) {
    *cli = (FusionCli){0};
    cli->params = PreprocessDefaults();
    cli->settings = FusionDefaults();
}

static bool ParseTriple(const char *text, double out[3]) {
    return sscanf(text, "%lf,%lf,%lf", &out[0], &out[1], &out[2]) == 3;
}

bool FusionCliHandle(FusionCli *cli, int option, const char *argument) {
    PreprocessParams *params = &cli->params;
    switch (option) {
        case FUSION_OPT_ORIGIN: cli->haveOrigin = ParseTriple(argument, cli->grid.originMm); return true;
        case FUSION_OPT_SHAPE: cli->haveShape = ParseTriple(argument, cli->shape); return true;
        case FUSION_OPT_VOXEL: cli->grid.voxelMm = atof(argument); return true;
        case FUSION_OPT_TRUNCATION: cli->settings.truncationMm = atof(argument); return true;
        case FUSION_OPT_NO_WEIGHTS: cli->settings.weights = false; return true;
        case FUSION_OPT_NO_BILINEAR: cli->settings.bilinear = false; return true;
        case FUSION_OPT_MIN_DEPTH: params->minDepthMm = atof(argument); return true;
        case FUSION_OPT_MAX_DEPTH: params->maxDepthMm = atof(argument); return true;
        case FUSION_OPT_PLATE_MARGIN: params->plateMarginMm = atof(argument); return true;
        case FUSION_OPT_MAX_HEIGHT: params->maxHeightMm = atof(argument); return true;
        case FUSION_OPT_CYLINDER: params->cylinderRadiusMm = atof(argument); return true;
        case FUSION_OPT_SUPPORT_DEPTH: params->supportDepthMm = atof(argument); return true;
        case FUSION_OPT_MIN_SUPPORT: params->minSupportPixels = atoll(argument); return true;
        case FUSION_OPT_MIN_COMPONENT: params->minComponentPixels = atoll(argument); return true;
        case FUSION_OPT_MIN_COSINE: params->minIncidenceCosine = atof(argument); return true;
        case FUSION_OPT_REFERENCE: params->referenceDepthMm = atof(argument); return true;
        case FUSION_OPT_NO_PREPROCESS: cli->settings.preprocess = false; return true;
        default: return false;
    }
}

bool FusionCliComplete(FusionCli *cli) {
    if (!cli->haveOrigin || !cli->haveShape || cli->grid.voxelMm <= 0) return false;
    for (int axis = 0; axis < 3; axis++) {
        if (cli->shape[axis] < 1) return false;
        cli->grid.shape[axis] = (int64_t)cli->shape[axis];
    }
    return true;
}
