"""C workers and the C coordinator (`astrea-dispatch`) over real mutual-TLS links on loopback: the merged volume equals single-node fusion."""

import asyncio
import signal
import time
from contextlib import contextmanager

import numpy as np
import pytest

from astrea_common.fusion import FusionSettings, FuseViews
from astrea_common.link import HubServer
from astrea_common.messages import Role
from astrea_common.tsdf import GridSpec
from astrea_common.view_preprocess import PreprocessParams
from coordinator.distributed import DispatchRun, DistributedError
from job_parts import BuildAssignParts
from sphere_scene import SMALL_GRID, Views
from test_secure_link import FreePort, MakeConfig, WaitUntil
from worker_native import WorkerProcess

NODES = {"host": {"roles": ["coordinator", "worker"]}, "worker-b": {"roles": ["worker"]}, "pi": {"roles": ["worker", "device-agent"]}}
PARAMS = PreprocessParams()
FUSION = FusionSettings(truncationMm=4.0 * SMALL_GRID.voxelMm)
CONNECT_S = 10.0
SLOW_WORKER_DELAY_S = 1.5
STUCK_WORKER_DELAY_S = 3600.0
BIG_GRID = GridSpec((-63.0, -63.0, -63.0), 1.0, (126, 126, 126))
BIG_FUSION = FusionSettings(truncationMm=4.0)


def SingleNode(views=None, grid=SMALL_GRID, fusion=FUSION):
    return FuseViews(views if views is not None else Views(), PARAMS, grid, fusion)


@contextmanager
def Cluster(pki, workerNames, views=None, grid=SMALL_GRID, fusion=FUSION, maxGridBytes=None, delays=None, **options):
    """The dispatcher starts first and waits for the workers, which keep retrying until the hub is up."""
    config = MakeConfig(pki, FreePort(), NODES)
    options.setdefault("minWorkers", len(workerNames))
    options.setdefault("waitS", CONNECT_S)
    run = DispatchRun(config, views if views is not None else Views(), grid, PARAMS, fusion, **options)
    workers = {name: WorkerProcess(config, name, maxGridBytes=(maxGridBytes or {}).get(name), delayS=(delays or {}).get(name)) for name in workerNames}
    try:
        yield run, workers
    finally:
        run.Stop()
        for worker in workers.values():
            worker.Stop()


def KillWorkerWhileFusing(run, worker, afterS=0.3):
    assert run.fusing.wait(CONNECT_S)
    time.sleep(afterS)
    worker.Kill()


def AssertSameVolume(distributed, single):
    assert np.allclose(distributed.weight, single.weight, rtol=1e-5)
    assert np.abs(distributed.tsdf - single.tsdf).max() < 1e-4
    assert np.abs(distributed.color - single.color).max() < 1e-2


@pytest.mark.parametrize("workerNames", [["host"], ["host", "worker-b", "pi"]])
def test_distributed_volume_equals_single_node_fusion(pki, workerNames):
    with Cluster(pki, workerNames) as (run, _):
        result = run.Result()
    single, singleKept = SingleNode()
    AssertSameVolume(result.volume, single)
    np.testing.assert_allclose(result.keptPercent, singleKept)
    assert sorted(stats.node for stats in result.workers) == sorted(workerNames)
    assert sum(stats.views for stats in result.workers) == 24
    assert result.failures == []


def test_views_are_dealt_to_the_workers_in_round_robin(pki):
    with Cluster(pki, ["host", "worker-b", "pi"]) as (run, _):
        result = run.Result()
    assert sorted(position for stats in result.workers for position in stats.positions) == list(range(24))
    for stats in result.workers:
        assert [b - a for a, b in zip(stats.positions, stats.positions[1:])] == [3] * 7


def test_fewer_views_than_workers_still_merges_exactly(pki):
    views = Views()[:2]
    with Cluster(pki, ["host", "worker-b", "pi"], views=views) as (run, _):
        result = run.Result()
    AssertSameVolume(result.volume, SingleNode(views)[0])
    assert len(result.workers) == 2


def test_a_worker_that_refuses_the_grid_hands_its_views_to_the_others(pki):
    with Cluster(pki, ["host", "worker-b"], maxGridBytes={"worker-b": 1024}) as (run, _):
        result = run.Result()
    single, singleKept = SingleNode()
    AssertSameVolume(result.volume, single)
    np.testing.assert_allclose(result.keptPercent, singleKept)
    assert [stats.node for stats in result.workers] == ["host", "host"], "the host ran its own share and then the views of worker-b"
    assert sum(stats.views for stats in result.workers) == 24
    assert len(result.failures) == 1 and "worker-b failed the job: grid needs" in result.failures[0]


def test_when_every_worker_refuses_the_grid_the_run_fails_and_says_why(pki):
    with Cluster(pki, ["host", "worker-b"], maxGridBytes={"host": 1024, "worker-b": 1024}) as (run, _):
        with pytest.raises(DistributedError, match="no workers left to fuse 24 of 24 views.*grid needs"):
            run.Result()


def test_killing_a_worker_in_the_middle_of_the_job_still_finishes_with_the_same_volume(pki):
    with Cluster(pki, ["host", "worker-b", "pi"], delays={"worker-b": SLOW_WORKER_DELAY_S}) as (run, workers):
        KillWorkerWhileFusing(run, workers["worker-b"])
        result = run.Result()
    single, singleKept = SingleNode()
    AssertSameVolume(result.volume, single)
    np.testing.assert_allclose(result.keptPercent, singleKept)
    assert sum(stats.views for stats in result.workers) == 24
    assert "worker-b" not in [stats.node for stats in result.workers]
    assert len(result.failures) == 1 and result.failures[0].startswith("worker-b: worker-b disconnected")


def test_a_worker_that_never_finishes_is_dropped_after_the_job_timeout(pki):
    with Cluster(pki, ["host", "worker-b"], delays={"worker-b": STUCK_WORKER_DELAY_S}, jobTimeoutS=1.0) as (run, _):
        result = run.Result()
    AssertSameVolume(result.volume, SingleNode()[0])
    assert result.failures == ["worker-b: worker-b did not finish within 1 s"]


def test_losing_the_only_worker_fails_with_the_views_it_left_unfused(pki):
    with Cluster(pki, ["worker-b"], delays={"worker-b": SLOW_WORKER_DELAY_S}) as (run, workers):
        KillWorkerWhileFusing(run, workers["worker-b"])
        with pytest.raises(DistributedError, match="no workers left to fuse 24 of 24 views .*disconnected"):
            run.Result()


def test_waiting_for_more_workers_than_connected_times_out(pki):
    with Cluster(pki, [], minWorkers=1, waitS=0.5) as (run, _):
        with pytest.raises(DistributedError, match="0 of 1 workers"):
            run.Result()


def test_link_stays_alive_while_a_worker_computes_for_longer_than_the_heartbeat_timeout(pki):
    from test_secure_link import HEARTBEAT_TIMEOUT_S

    views = Views()[:6]
    with Cluster(pki, ["worker-b"], views=views, grid=BIG_GRID, fusion=BIG_FUSION) as (run, _):
        result = run.Result()
    assert result.workers[0].fusionSeconds > HEARTBEAT_TIMEOUT_S, "the job must outlast the heartbeat timeout for this test to mean anything"
    AssertSameVolume(result.volume, SingleNode(views, BIG_GRID, BIG_FUSION)[0])


def test_statistics_follow_the_order_of_the_views_even_when_sessions_repeat_view_indices(pki):
    views = Views() + Views()
    with Cluster(pki, ["host", "worker-b", "pi"], views=views) as (run, _):
        result = run.Result()
    single, singleKept = SingleNode(views)
    np.testing.assert_allclose(result.keptPercent, singleKept)
    assert len(set(round(value, 3) for value in singleKept)) > 1, "the views must differ for this test to mean anything"
    AssertSameVolume(result.volume, single)


def test_worker_reports_the_bytes_it_received_and_returned(pki):
    with Cluster(pki, ["host", "worker-b"]) as (run, _):
        result = run.Result()
    assert all(stats.sentBytes > 0 and stats.receivedBytes > 0 for stats in result.workers)


def test_a_dispatcher_that_is_told_to_stop_exits_without_a_volume(pki):
    with Cluster(pki, ["worker-b"], delays={"worker-b": STUCK_WORKER_DELAY_S}) as (run, _):
        assert run.fusing.wait(CONNECT_S)
        run.process.send_signal(signal.SIGTERM)
        with pytest.raises(KeyboardInterrupt):
            run.Result()


def RunSecondDispatcher(config, worker):
    second = DispatchRun(config, Views(), SMALL_GRID, PARAMS, FUSION, minWorkers=1, waitS=CONNECT_S)
    try:
        return second.Result()
    finally:
        second.Stop()


def test_worker_recovers_from_a_coordinator_that_stopped_halfway_through_sending_a_job(pki):
    async def sendOnePartThenStop(config):
        hub = HubServer(config, onMessage=None)
        await hub.Start()
        try:
            await WaitUntil(lambda: ("worker-b", Role.WORKER) in hub.peers, CONNECT_S)
            parts = BuildAssignParts("abandoned", SMALL_GRID, PARAMS, FUSION, Views()[:3], maxPartBytes=1)
            assert len(parts) == 3
            await hub.Send("worker-b", Role.WORKER, parts[0])
            await asyncio.sleep(0.2)
        finally:
            await hub.Stop()

    config = MakeConfig(pki, FreePort(), NODES)
    worker = WorkerProcess(config, "worker-b")
    try:
        asyncio.run(sendOnePartThenStop(config))
        result = RunSecondDispatcher(config, worker)
    finally:
        worker.Stop()
    AssertSameVolume(result.volume, SingleNode()[0])


def test_worker_still_computing_for_a_dead_coordinator_does_not_refuse_the_next_one(pki):
    config = MakeConfig(pki, FreePort(), NODES)
    worker = WorkerProcess(config, "worker-b")
    first = DispatchRun(config, Views()[:6], BIG_GRID, PARAMS, BIG_FUSION, minWorkers=1, waitS=CONNECT_S)
    try:
        assert first.fusing.wait(CONNECT_S)
        time.sleep(0.5)
        first.process.kill()
        with pytest.raises(DistributedError):
            first.Result()
        result = RunSecondDispatcher(config, worker)
    finally:
        first.Stop()
        worker.Stop()
    AssertSameVolume(result.volume, SingleNode()[0])


def test_worker_exits_cleanly_after_a_job_when_it_is_told_to_stop(pki):
    """Under `make test-san` a leak or a memory error in the worker makes its exit code non-zero."""
    with Cluster(pki, ["worker-b"]) as (run, workers):
        run.Result()
        assert workers["worker-b"].Stop() == 0
