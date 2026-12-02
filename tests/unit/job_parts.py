"""Builds `JOB_ASSIGN` parts in Python so tests can send the C worker valid, damaged and abandoned jobs.

The production encoder is the C one (`jobs/`); this one only has to produce the same wire format, which is what makes
the worker tests meaningful: the worker decodes input that did not come from its own codec.
"""

from __future__ import annotations

import dataclasses
from typing import Callable, Sequence, TypeVar

import numpy as np

from astrea_common.fusion import FusionSettings
from astrea_common.messages import ArrayBlob, GridPayload, IntrinsicsPayload, JobAssign, ViewPayload
from astrea_common.tsdf import GridSpec
from astrea_common.view_package import ViewPackage
from astrea_common.view_preprocess import PreprocessParams

ZSTD_LEVEL = 3
MAX_PART_BYTES = 1024 * 1024

Item = TypeVar("Item")


def ViewToPayload(view: ViewPackage) -> ViewPayload:
    k = view.intrinsics
    return ViewPayload(
        view.index,
        IntrinsicsPayload(k.fx, k.fy, k.cx, k.cy, k.width, k.height),
        tuple(float(value) for value in np.asarray(view.rotation, dtype=np.float64).reshape(-1)),
        tuple(float(value) for value in np.asarray(view.translationMm, dtype=np.float64).reshape(-1)),
        ArrayBlob.FromNumpy(np.asarray(view.rgb, dtype=np.uint8), level=ZSTD_LEVEL),
        ArrayBlob.FromNumpy(np.asarray(view.depthM, dtype=np.float32), level=ZSTD_LEVEL),
    )


def GridToPayload(grid: GridSpec) -> GridPayload:
    return GridPayload(tuple(float(value) for value in grid.originMm), float(grid.voxelMm), tuple(int(value) for value in grid.shape))


def ParamsToPayload(params: PreprocessParams, fusion: FusionSettings) -> dict:
    return {"preprocess": dataclasses.asdict(params), "weights": fusion.weights, "bilinear": fusion.bilinear}


def ViewPayloadBytes(view: ViewPayload) -> int:
    return len(view.rgb.data) + len(view.depthM.data)


def GroupBySize(items: Sequence[Item], sizeOf: Callable[[Item], int], maxBytes: int) -> list[list[Item]]:
    groups: list[list[Item]] = []
    current: list[Item] = []
    currentBytes = 0
    for item in items:
        size = sizeOf(item)
        if current and currentBytes + size > maxBytes:
            groups.append(current)
            current, currentBytes = [], 0
        current.append(item)
        currentBytes += size
    groups.append(current)
    return groups


def BuildAssignParts(
    jobId: str, grid: GridSpec, params: PreprocessParams, fusion: FusionSettings, views: Sequence[ViewPackage], maxPartBytes: int = MAX_PART_BYTES
) -> list[JobAssign]:
    groups = GroupBySize([ViewToPayload(view) for view in views], ViewPayloadBytes, maxPartBytes)
    gridPayload, paramsPayload = GridToPayload(grid), ParamsToPayload(params, fusion)
    return [JobAssign(jobId, index, len(groups), gridPayload, fusion.truncationMm, paramsPayload, tuple(group)) for index, group in enumerate(groups)]
