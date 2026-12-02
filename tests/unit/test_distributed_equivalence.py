"""M4 invariant checked early: preprocessing is per view, so splitting views across workers and merging
the partial volumes gives the same volume as fusing every view in one node."""

import numpy as np

from astrea_common.fusion import FuseViews
from astrea_common.view_preprocess import PreprocessParams
from sphere_scene import SMALL_GRID, SPHERE_RADIUS_MM, Views, WeightedMerge

WORKERS = 3


def Fuse(views):
    return FuseViews(views, PreprocessParams(), SMALL_GRID)[0]


def test_split_and_merged_volumes_equal_single_node_fusion():
    views = Views()
    single = Fuse(views)
    parts = [Fuse(views[worker::WORKERS]) for worker in range(WORKERS)]
    merged = parts[0]
    for part in parts[1:]:
        merged = WeightedMerge(merged, part)
    assert np.allclose(merged.weight, single.weight, rtol=1e-5)
    assert np.abs(merged.tsdf - single.tsdf).max() < 1e-4
    assert np.abs(merged.color - single.color).max() < 1e-2


def test_plate_does_not_enter_the_volume():
    volume = Fuse(Views())
    x, y, z = np.meshgrid(*(SMALL_GRID.AxisMm(axis) for axis in range(3)), indexing="ij")
    surface = (volume.weight > 0) & (np.abs(volume.tsdf) < 0.5)
    assert surface.sum() > 100
    assert np.all(np.sqrt(x**2 + y**2 + z**2)[surface] < SPHERE_RADIUS_MM + 2 * SMALL_GRID.voxelMm)
