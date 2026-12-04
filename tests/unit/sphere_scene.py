"""Analytic sphere scene shared by the TSDF, meshing and renderer tests."""

import math

import numpy as np

from astrea_common.fusion import FuseViews, FusionSettings
from astrea_common.mesh import TriangleMesh
from astrea_common.rgbd_frame import Intrinsics
from astrea_common.tsdf import GridSpec, TsdfVolume
from astrea_common.view_package import ViewPackage
from astrea_common.view_preprocess import PreprocessParams
from capture_service.synthetic_ring import PlaneDepthMapM, ViewPose

SPHERE_RADIUS_MM = 30.0
CAMERA_DISTANCE_MM = 200.0
INTRINSICS = Intrinsics(fx=200.0, fy=200.0, cx=80.0, cy=60.0, width=160, height=120)
SMALL_GRID = GridSpec(originMm=(-63.0, -63.0, -63.0), voxelMm=2.0, shape=(64, 64, 64))
COLOR = (200, 100, 50)


def AroundPoses(azimuthStepDeg=30, elevationsDeg=(-45, 0, 45)):
    poses = [ViewPose(az, el, CAMERA_DISTANCE_MM) for el in elevationsDeg for az in range(0, 360, azimuthStepDeg)]
    return [pose.PlateToCamera() for pose in poses]


def SphereDepthMm(rotation, translationMm, intrinsics=INTRINSICS, radius=SPHERE_RADIUS_MM):
    """Exact z-depth of a sphere centred on the plate origin, 0 where the ray misses it."""
    v, u = np.indices((intrinsics.height, intrinsics.width))
    rays = np.stack([(u - intrinsics.cx) / intrinsics.fx, (v - intrinsics.cy) / intrinsics.fy, np.ones(u.shape)], axis=-1)
    center = translationMm
    rayDotCenter = rays @ center
    raySquared = np.sum(rays**2, axis=-1)
    discriminant = rayDotCenter**2 - raySquared * (center @ center - radius**2)
    hit = discriminant >= 0
    depth = (rayDotCenter - np.sqrt(np.where(hit, discriminant, 0.0))) / raySquared
    return np.where(hit, depth, 0.0).astype(np.float32)


def UvSphereMesh(radius=SPHERE_RADIUS_MM, rings=120, segments=240) -> TriangleMesh:
    theta = np.linspace(0.0, math.pi, rings + 1)[:, None]
    phi = np.linspace(0.0, 2 * math.pi, segments, endpoint=False)[None, :]
    vertices = np.stack([radius * np.sin(theta) * np.cos(phi), radius * np.sin(theta) * np.sin(phi), radius * np.cos(theta) + 0 * phi], axis=-1).reshape(-1, 3)
    index = np.arange((rings + 1) * segments).reshape(rings + 1, segments)
    nextSegment = np.roll(index, -1, axis=1)
    a, b, c, d = index[:-1], nextSegment[:-1], index[1:], nextSegment[1:]
    faces = np.concatenate([np.stack([a, c, b], axis=-1).reshape(-1, 3), np.stack([b, c, d], axis=-1).reshape(-1, 3)])
    return TriangleMesh(vertices, faces)


PLATE_VIEW_DISTANCE_MM = 300.0


def SphereOnPlateView(index: int, azimuthDeg: float, elevationDeg: float) -> ViewPackage:
    """A sphere standing on the plate, seen from the given direction, with a colour gradient that changes per view."""
    pose = ViewPose(azimuthDeg, elevationDeg, PLATE_VIEW_DISTANCE_MM)
    rotation, translation = pose.PlateToCamera()
    sphereMm = SphereDepthMm(rotation, translation)
    planeMm = PlaneDepthMapM(pose, INTRINSICS.Matrix(), INTRINSICS.width, INTRINSICS.height) * 1000.0
    depthMm = np.where((sphereMm > 0) & ((planeMm == 0) | (sphereMm < planeMm)), sphereMm, planeMm)
    rows, cols = np.indices((INTRINSICS.height, INTRINSICS.width))
    rgb = np.stack([(cols * 255 // INTRINSICS.width + index * 7) % 256, rows * 255 // INTRINSICS.height, np.full(rows.shape, COLOR[2])], axis=-1).astype(np.uint8)
    return ViewPackage(index, rgb, (depthMm / 1000.0).astype(np.float32), INTRINSICS, rotation, translation, azimuthDeg, elevationDeg, 0.0)


def Views() -> list[ViewPackage]:
    return [SphereOnPlateView(i, az, el) for i, (el, az) in enumerate((el, az) for el in (30.0, 55.0) for az in range(0, 360, 30))]


def SphereViews(poses, rgb=None) -> list[ViewPackage]:
    """Views of the bare sphere (no plate) from the given (rotation, translation) poses, colour constant unless `rgb` says otherwise."""
    colour = np.full((INTRINSICS.height, INTRINSICS.width, 3), COLOR, dtype=np.uint8)
    return [
        ViewPackage(index, colour if rgb is None else rgb(index), (SphereDepthMm(rotation, translation) / 1000.0).astype(np.float32), INTRINSICS, rotation, translation, 0.0, 0.0, 0.0)
        for index, (rotation, translation) in enumerate(poses)
    ]


UNFILTERED = PreprocessParams()
AS_GIVEN = FusionSettings(weights=False, preprocess=False)


def IntegrateAsGiven(views, grid: GridSpec, settings: FusionSettings = AS_GIVEN) -> TsdfVolume:
    """Fuses the depth maps as they are: no clean-up, and every observation weighs 1 unless `settings` asks for weights."""
    return FuseViews(views, UNFILTERED, grid, settings)[0]


def WeightedMerge(first: TsdfVolume, second: TsdfVolume) -> TsdfVolume:
    """Reference of the exact merge D = (w1 d1 + w2 d2) / (w1 + w2), for the tests that compare partial volumes with the whole."""
    merged = TsdfVolume(first.grid, truncationMm=first.truncationMm)
    total = first.weight.astype(np.float64) + second.weight
    observed = total > 0
    safeTotal = np.where(observed, total, 1.0)
    merged.tsdf = np.where(observed, (first.weight * first.tsdf.astype(np.float64) + second.weight * second.tsdf) / safeTotal, 1.0).astype(np.float32)
    merged.color = ((first.weight[..., None] * first.color + second.weight[..., None] * second.color) / safeTotal[..., None]).astype(np.float32)
    merged.weight = total.astype(np.float32)
    return merged
