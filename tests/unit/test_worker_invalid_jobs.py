"""The C worker decodes network input itself, so it must refuse hostile or damaged jobs with an error result and keep working."""

import asyncio
import dataclasses

import pytest

from astrea_common.fusion import FusionSettings
from astrea_common.job_codec import BuildAssignParts
from astrea_common.link import HubServer
from astrea_common.messages import ArrayBlob, JobResult, JobStatus, Role
from astrea_common.view_preprocess import PreprocessParams
from sphere_scene import SMALL_GRID
from test_distributed_equivalence import Views
from test_distributed_reconstruction import CONNECT_S, NODES
from test_secure_link import FreePort, MakeConfig, WaitUntil
from worker_native import WorkerProcess

FUSION = FusionSettings(truncationMm=4.0 * SMALL_GRID.voxelMm)
RESULT_WAIT_S = 10.0


async def RunAgainstWorker(pki, parts):
    """Sends the given job parts, then a valid job, and returns every result the worker answered with."""
    results: list[JobResult] = []

    async def OnMessage(connection, message):
        if isinstance(message, JobResult):
            results.append(message)

    config = MakeConfig(pki, FreePort(), NODES)
    hub = HubServer(config, onMessage=OnMessage)
    await hub.Start()
    worker = WorkerProcess(config, "worker-b")
    try:
        await WaitUntil(lambda: ("worker-b", Role.WORKER) in hub.peers, CONNECT_S)
        for part in parts:
            await hub.Send("worker-b", Role.WORKER, part)
        good = BuildAssignParts("good", SMALL_GRID, PreprocessParams(), FUSION, Views()[:2])
        for part in good:
            await hub.Send("worker-b", Role.WORKER, part)
        await WaitUntil(lambda: any(result.jobId == "good" for result in results), RESULT_WAIT_S)
        return results
    finally:
        await asyncio.to_thread(worker.Stop)
        await hub.Stop()


def FirstJobParts(jobId: str):
    return BuildAssignParts(jobId, SMALL_GRID, PreprocessParams(), FUSION, Views()[:3], maxPartBytes=1)


def ErrorOf(results, jobId):
    return next(result for result in results if result.jobId == jobId and result.status is JobStatus.ERROR).error


def test_a_corrupt_compressed_view_is_refused_and_the_next_job_still_runs(pki):
    parts = FirstJobParts("corrupt")
    view = parts[0].views[0]
    damaged = dataclasses.replace(view, depthM=dataclasses.replace(view.depthM, data=b"not a zstd frame"))
    parts[0] = dataclasses.replace(parts[0], views=(damaged,))
    results = asyncio.run(RunAgainstWorker(pki, parts[:1]))
    assert "invalid job" in ErrorOf(results, "corrupt")
    assert next(result for result in results if result.jobId == "good").status is JobStatus.OK


def test_parts_that_disagree_on_the_grid_are_refused(pki):
    parts = FirstJobParts("disagree")
    other = dataclasses.replace(parts[1].grid, voxelMm=parts[1].grid.voxelMm * 2)
    parts[1] = dataclasses.replace(parts[1], grid=other)
    results = asyncio.run(RunAgainstWorker(pki, parts[:2]))
    assert "disagree on grid or parameters" in ErrorOf(results, "disagree")


def test_a_part_that_arrives_twice_is_refused(pki):
    parts = FirstJobParts("twice")
    results = asyncio.run(RunAgainstWorker(pki, [parts[0], parts[0]]))
    assert "arrived twice" in ErrorOf(results, "twice")


def test_a_job_announcing_too_many_parts_is_refused(pki):
    part = dataclasses.replace(FirstJobParts("huge")[0], parts=1_000_000)
    results = asyncio.run(RunAgainstWorker(pki, [part]))
    assert "above" in ErrorOf(results, "huge")


def test_rgb_and_depth_of_different_sizes_are_refused(pki):
    parts = FirstJobParts("shape")
    view = parts[0].views[0]
    smallRgb = ArrayBlob.FromNumpy(view.rgb.ToNumpy()[:-1])
    parts[0] = dataclasses.replace(parts[0], views=(dataclasses.replace(view, rgb=smallRgb),))
    results = asyncio.run(RunAgainstWorker(pki, parts[:1]))
    assert "invalid job" in ErrorOf(results, "shape")


def test_a_blob_that_inflates_beyond_its_shape_is_refused(pki):
    parts = FirstJobParts("inflate")
    view = parts[0].views[0]
    rgb = view.rgb
    bigger = ArrayBlob.FromNumpy(view.rgb.ToNumpy().repeat(2, axis=0))
    lying = dataclasses.replace(rgb, data=bigger.data)
    parts[0] = dataclasses.replace(parts[0], views=(dataclasses.replace(view, rgb=lying),))
    results = asyncio.run(RunAgainstWorker(pki, parts[:1]))
    assert "invalid job" in ErrorOf(results, "inflate")
