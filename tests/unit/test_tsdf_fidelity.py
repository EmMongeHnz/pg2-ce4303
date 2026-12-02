import numpy as np

from astrea_common.fusion import FusionSettings
from astrea_common.rgbd_frame import Intrinsics
from astrea_common.tsdf import GridSpec, TsdfVolume
from astrea_common.view_package import ViewPackage
from sphere_scene import COLOR, INTRINSICS, SMALL_GRID, AroundPoses, IntegrateAsGiven, SphereViews, WeightedMerge

CAMERA = Intrinsics(fx=200.0, fy=200.0, cx=80.0, cy=60.0, width=160, height=120)
PLANE_GRID = GridSpec(originMm=(-20.0, -20.0, 285.0), voxelMm=1.0, shape=(40, 40, 30))
TILT = np.radians(50.0)
IDENTITY = np.eye(3)
ORIGIN = np.zeros(3)


def FrontalView(depthMm: np.ndarray, rgb: np.ndarray | None = None) -> ViewPackage:
    colour = np.zeros((CAMERA.height, CAMERA.width, 3), np.uint8) if rgb is None else rgb
    return ViewPackage(0, colour, (depthMm / 1000.0).astype(np.float32), CAMERA, IDENTITY, ORIGIN, 0.0, 0.0, 0.0)


def TiltedPlaneDepthMm() -> np.ndarray:
    v, u = np.indices((CAMERA.height, CAMERA.width))
    ray = np.stack([(u - CAMERA.cx) / CAMERA.fx, (v - CAMERA.cy) / CAMERA.fy, np.ones(u.shape)], axis=-1)
    normal = np.array([0.0, -np.sin(TILT), np.cos(TILT)])
    return (300.0 * np.cos(TILT) / (ray @ normal)).astype(np.float32)


def AnalyticTsdf(volume: TsdfVolume) -> np.ndarray:
    x, y, z = np.meshgrid(*(volume.grid.AxisMm(axis) for axis in range(3)), indexing="ij")
    normal = np.array([0.0, -np.sin(TILT), np.cos(TILT)])
    surfaceZ = 300.0 * np.cos(TILT) / (x / z * normal[0] + y / z * normal[1] + normal[2])
    return np.minimum((surfaceZ - z) / volume.truncationMm, 1.0)


def SurfaceError(bilinear: bool) -> float:
    volume = IntegrateAsGiven([FrontalView(TiltedPlaneDepthMm())], PLANE_GRID, FusionSettings(weights=False, bilinear=bilinear, preprocess=False))
    expected = AnalyticTsdf(volume)
    nearSurface = (volume.weight > 0) & (np.abs(expected) < 0.5)
    assert nearSurface.sum() > 500
    return float(np.abs(volume.tsdf[nearSurface] - expected[nearSurface]).mean())


def test_bilinear_sampling_follows_a_tilted_surface_better_than_nearest_pixel():
    assert SurfaceError(bilinear=True) < 0.5 * SurfaceError(bilinear=False)


def test_bilinear_sampling_does_not_bridge_a_depth_jump():
    depth = np.full((CAMERA.height, CAMERA.width), 300.0, dtype=np.float32)
    depth[:, CAMERA.width // 2 :] = 360.0
    view = FrontalView(depth)
    smooth = IntegrateAsGiven([view], PLANE_GRID, FusionSettings(weights=False, bilinear=True, preprocess=False))
    nearest = IntegrateAsGiven([view], PLANE_GRID, FusionSettings(weights=False, bilinear=False, preprocess=False))
    assert np.allclose(smooth.tsdf, nearest.tsdf, atol=1e-6)
    assert np.array_equal(smooth.weight, nearest.weight)


def GradientRgb(shift: int) -> np.ndarray:
    v, u = np.indices((INTRINSICS.height, INTRINSICS.width))
    return np.stack([(u * 255 // INTRINSICS.width + shift) % 256, v * 255 // INTRINSICS.height, np.full(u.shape, 90 + shift)], axis=-1).astype(np.uint8)


WEIGHTED = FusionSettings(weights=True, preprocess=False)


def test_weighted_volumes_with_varying_colour_merge_exactly():
    views = SphereViews(AroundPoses(), rgb=GradientRgb)
    single = IntegrateAsGiven(views, SMALL_GRID, WEIGHTED)
    merged = WeightedMerge(IntegrateAsGiven(views[::2], SMALL_GRID, WEIGHTED), IntegrateAsGiven(views[1::2], SMALL_GRID, WEIGHTED))
    assert len(np.unique(single.weight[single.weight > 0])) > 10, "the weights must vary for this test to mean anything"
    assert np.allclose(merged.weight, single.weight, rtol=1e-5)
    assert np.abs(merged.tsdf - single.tsdf).max() < 1e-4
    assert np.abs(merged.color - single.color).max() < 1e-2


def test_colour_keeps_tracking_the_mean_after_many_observations():
    pose = AroundPoses()[0]
    views = SphereViews([pose] * 100, rgb=lambda index: np.full((INTRINSICS.height, INTRINSICS.width, 3), 0 if index < 50 else 100, np.uint8))
    volume = IntegrateAsGiven(views, SMALL_GRID)
    surface = (volume.weight > 0) & (np.abs(volume.tsdf) < 0.5)
    assert surface.sum() > 50
    assert np.allclose(volume.color[surface], 50.0, atol=1e-3)


def test_cube_grid_matches_the_default_grid():
    assert GridSpec.Cube(250.0, 250.0 / 192) == GridSpec.Default()


def test_grid_fitted_to_bounds_contains_the_box_with_margin():
    low, high = np.array([-30.0, -25.0, 0.0]), np.array([30.0, 25.0, 80.0])
    grid = GridSpec.FitToBounds(low, high, voxelMm=0.65, marginMm=8.0)
    for axis in range(3):
        axisValues = grid.AxisMm(axis)
        assert axisValues[0] <= low[axis] - 8.0 + 1e-9
        assert axisValues[-1] >= high[axis] + 8.0 - 1e-9
        assert axisValues[-1] - (high[axis] + 8.0) < 0.65 + 1e-9
    assert grid.memoryBytes == grid.voxelCount * 20
