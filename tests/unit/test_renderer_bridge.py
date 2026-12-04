"""The viewer socket of astrea-host (C): a fake renderer drives the camera and receives the camera state."""

import asyncio
import struct

import pytest

from astrea_common.holo_event import ButtonCode
from host_native import DrainStates, HostProcess, ReadState, ReadUntil, WaitForSocket
from render_records import INPUT_STRUCT, EncodeInput, InputAction, InputKind, RendererInput
from test_secure_link import FreePort, MakeConfig, WaitUntil

TIMEOUT_S = 2.0
MODELS = "cup,bunny"


def Press(action: InputAction) -> bytes:
    return EncodeInput(RendererInput(InputKind.ACTION_PRESS, action, 0.0))


def Release(action: InputAction) -> bytes:
    return EncodeInput(RendererInput(InputKind.ACTION_RELEASE, action, 0.0))


def RunWithHost(pki, tmp_path, scenario):
    async def main():
        config = MakeConfig(pki, FreePort(), devicePort=FreePort())
        modelsDir = tmp_path / "models"
        modelsDir.mkdir()
        socketPath = tmp_path / "viewer.sock"
        host = HostProcess(config, tmp_path, modelsDir, socketPath, models=MODELS)
        try:
            await WaitUntil(lambda: host.HasLine("astrea-host listening"))
            return await scenario(host, socketPath)
        finally:
            assert host.Stop() == 0, "a sanitizer build exits with a non-zero code on a memory error"

    return asyncio.run(main())


def test_a_new_renderer_receives_the_current_state(pki, tmp_path):
    async def scenario(host, path):
        reader, writer = await WaitForSocket(path)
        state = await ReadState(reader)
        writer.close()
        return state

    state = RunWithHost(pki, tmp_path, scenario)
    assert (state.yaw, state.pitch, state.zoom, state.modelId) == (0.0, 20.0, 1.0, "cup")


def test_a_held_key_turns_the_camera_and_the_state_comes_back(pki, tmp_path):
    async def scenario(host, path):
        reader, writer = await WaitForSocket(path)
        writer.write(Press(InputAction.YAW_RIGHT))
        turning = await ReadUntil(reader, lambda state: state.yaw > 5.0)
        writer.write(Release(InputAction.YAW_RIGHT))
        await asyncio.sleep(0.3)
        settled = await DrainStates(reader)
        stillMoving = await DrainStates(reader)
        writer.close()
        return turning, settled, stillMoving

    turning, settled, stillMoving = RunWithHost(pki, tmp_path, scenario)
    assert turning.yaw > 5.0
    assert settled and settled[-1].yaw > turning.yaw
    assert stillMoving == [], "after the key was released no state changes any more"


def test_next_model_and_auto_rotation_inputs_are_applied(pki, tmp_path):
    async def scenario(host, path):
        reader, writer = await WaitForSocket(path)
        await ReadState(reader)
        writer.write(Press(InputAction.NEXT_MODEL))
        model = await ReadUntil(reader, lambda state: state.modelId == "bunny")
        writer.write(Press(InputAction.TOGGLE_AUTO_ROTATE))
        rotated = await ReadUntil(reader, lambda state: state.yaw > 1.0)
        writer.close()
        return model, rotated

    model, rotated = RunWithHost(pki, tmp_path, scenario)
    assert model.modelId == "bunny"
    assert rotated.yaw > 1.0 and rotated.modelId == "bunny"


def test_mouse_movement_turns_the_camera(pki, tmp_path):
    async def scenario(host, path):
        reader, writer = await WaitForSocket(path)
        await ReadState(reader)
        writer.write(EncodeInput(RendererInput(InputKind.MOUSE_DELTA, 0, 100.0)))
        state = await ReadUntil(reader, lambda state: state.yaw != 0.0)
        writer.close()
        return state

    assert RunWithHost(pki, tmp_path, scenario).yaw == pytest.approx((-100.0 * 0.3) % 360.0, rel=1e-6)


def test_closing_the_renderer_releases_its_held_keys(pki, tmp_path):
    async def scenario(host, path):
        reader, writer = await WaitForSocket(path)
        await ReadState(reader)
        writer.write(Press(InputAction.YAW_RIGHT))
        await ReadUntil(reader, lambda state: state.yaw > 1.0)
        writer.close()
        await writer.wait_closed()
        await WaitUntil(lambda: host.HasLine("viewer disconnected"))
        await asyncio.sleep(0.15)
        again, againWriter = await WaitForSocket(path)
        first = await ReadState(again)
        later = await DrainStates(again, quietS=0.4)
        againWriter.close()
        return first, later

    first, later = RunWithHost(pki, tmp_path, scenario)
    assert first.yaw > 1.0
    assert later == [], "the camera stopped when the renderer that held the key went away"


def test_a_second_renderer_replaces_the_first(pki, tmp_path):
    async def scenario(host, path):
        firstReader, firstWriter = await WaitForSocket(path)
        await ReadState(firstReader)
        secondReader, secondWriter = await WaitForSocket(path)
        await ReadState(secondReader)
        firstEnded = await asyncio.wait_for(firstReader.read(1), timeout=TIMEOUT_S)
        secondWriter.close()
        firstWriter.close()
        return firstEnded, host.Count("viewer disconnected")

    firstEnded, disconnects = RunWithHost(pki, tmp_path, scenario)
    assert firstEnded == b""
    assert disconnects == 0, "a replaced renderer is not reported as a departure"


def test_an_unknown_action_is_ignored(pki, tmp_path):
    async def scenario(host, path):
        reader, writer = await WaitForSocket(path)
        await ReadState(reader)
        writer.write(EncodeInput(RendererInput(InputKind.ACTION_PRESS, 99, 0.0)))
        writer.write(Press(InputAction.NEXT_MODEL))
        state = await ReadUntil(reader, lambda state: state.modelId == "bunny")
        writer.close()
        return state

    assert RunWithHost(pki, tmp_path, scenario).modelId == "bunny"


def test_records_cut_anywhere_are_put_together(pki, tmp_path):
    async def scenario(host, path):
        reader, writer = await WaitForSocket(path)
        await ReadState(reader)
        record = Press(InputAction.NEXT_MODEL)
        writer.write(record[:3])
        await writer.drain()
        await asyncio.sleep(0.1)
        writer.write(record[3:])
        state = await ReadUntil(reader, lambda state: state.modelId == "bunny")
        writer.close()
        return state

    assert RunWithHost(pki, tmp_path, scenario).modelId == "bunny"


def test_a_record_of_an_unknown_kind_drops_the_renderer(pki, tmp_path):
    async def scenario(host, path):
        reader, writer = await WaitForSocket(path)
        await ReadState(reader)
        writer.write(INPUT_STRUCT.pack(77, 1, 0, 0.0))
        ended = await asyncio.wait_for(reader.read(1), timeout=TIMEOUT_S)
        await WaitUntil(lambda: host.HasLine("viewer disconnected"))
        replacement, replacementWriter = await WaitForSocket(path)
        state = await ReadState(replacement)
        replacementWriter.close()
        return ended, state

    ended, state = RunWithHost(pki, tmp_path, scenario)
    assert ended == b""
    assert state.modelId == "cup", "the host keeps serving after dropping a bad renderer"
