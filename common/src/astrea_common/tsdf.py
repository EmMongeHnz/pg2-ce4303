"""Truncated signed distance volume on a fixed common grid, as the data the Python side reads (the fusion itself is in C).

Arrays are indexed [ix, iy, iz]; voxel (i, j, k) is centred at `originMm + voxelMm * (i, j, k)` in the
plate frame (millimetres, z up, the same frame as the ArUco ring pose).

Every observation adds its weight (1 unless the view supplies a weight map) to a running weighted average
and the weight is never capped, so volumes built from disjoint sets of views merge exactly. Colour is kept as a
float32 weighted mean: a uint8 running mean stops changing once the weight is large, because every new sample
rounds to zero change.
"""

from __future__ import annotations

import math
from dataclasses import dataclass

import numpy as np

TRUNCATION_VOXELS = 4.0
PLATE_CLEARANCE_MM = 10.0
BYTES_PER_VOXEL = 4 + 4 + 12
DEFAULT_CUBE_MM = 250.0
DEFAULT_CUBE_VOXELS = 192
GRID_SIZE_EPSILON = 1e-9


@dataclass(frozen=True)
class GridSpec:
    originMm: tuple[float, float, float]
    voxelMm: float
    shape: tuple[int, int, int]

    @staticmethod
    def Default() -> "GridSpec":
        """25 cm cube at 192 voxels per side, centred on the plate axis and starting just below the plate."""
        return GridSpec.Cube(DEFAULT_CUBE_MM, DEFAULT_CUBE_MM / DEFAULT_CUBE_VOXELS)

    @staticmethod
    def Cube(sideMm: float, voxelMm: float) -> "GridSpec":
        count = math.ceil(sideMm / voxelMm - GRID_SIZE_EPSILON)
        half = voxelMm / 2
        return GridSpec((-sideMm / 2 + half, -sideMm / 2 + half, -PLATE_CLEARANCE_MM + half), voxelMm, (count, count, count))

    @staticmethod
    def FitToBounds(lowMm: np.ndarray, highMm: np.ndarray, voxelMm: float, marginMm: float) -> "GridSpec":
        """Smallest grid with the given voxel size that contains the box plus `marginMm` on every side."""
        low = np.asarray(lowMm, dtype=np.float64) - marginMm
        span = np.asarray(highMm, dtype=np.float64) + marginMm - low
        shape = tuple(int(math.ceil(side / voxelMm - GRID_SIZE_EPSILON)) + 1 for side in span)
        return GridSpec(tuple(float(value) for value in low), voxelMm, shape)

    @property
    def voxelCount(self) -> int:
        return int(np.prod(self.shape, dtype=np.int64))

    @property
    def memoryBytes(self) -> int:
        return self.voxelCount * BYTES_PER_VOXEL

    def AxisMm(self, axis: int) -> np.ndarray:
        return self.originMm[axis] + self.voxelMm * np.arange(self.shape[axis])


class TsdfVolume:
    def __init__(self, grid: GridSpec, truncationVoxels: float = TRUNCATION_VOXELS, truncationMm: float | None = None, allocate: bool = True) -> None:
        self.grid = grid
        self.truncationMm = truncationMm if truncationMm is not None else truncationVoxels * grid.voxelMm
        self.tsdf = np.ones(grid.shape, dtype=np.float32) if allocate else np.empty(0, dtype=np.float32)
        self.weight = np.zeros(grid.shape, dtype=np.float32) if allocate else np.empty(0, dtype=np.float32)
        self.color = np.zeros((*grid.shape, 3), dtype=np.float32) if allocate else np.empty(0, dtype=np.float32)
