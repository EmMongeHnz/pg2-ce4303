"""astrea-host (C) with the real C device agent over mutual TLS: buttons in, the same camera state out to both viewers."""

import asyncio
import os
import signal
import time
from pathlib import Path

from astrea_common.holo_event import ButtonCode, EncodeHoloEvent, EventValue
from astrea_common.messages import InputEvent, InputSource
from astrea_common.net_daemon import FindProgram
from host_native import DrainStates, HostProcess, ListModelIds, ReadState, ReadUntil, WaitForSocket
from render_records import EncodeInput, InputAction, InputKind, RendererInput
from test_secure_link import FreePort, MakeConfig, WaitUntil

WAIT_S = 8.0
REPEAT_S = 0.05
AGENT = FindProgram("astrea-device-agent", "ASTREA_DEVICE_AGENT")


class World:
    """The host service, the C agent of the Pi with a FIFO instead of the driver, and a fake renderer on each side."""

    def __init__(self, pki, tmp_path: Path, models: dict[str, bytes]) -> None:
        self.config = MakeConfig(pki, FreePort(), devicePort=FreePort())
        self.configFile = tmp_path / "config.toml"
        self.configFile.write_text(self.config.ToToml())
        self.hostModels = tmp_path / "host-models"
        self.hostModels.mkdir()
        for name, data in models.items():
            (self.hostModels / f"{name}.glb").write_bytes(data)
        self.piModels = tmp_path / "pi-models"
        self.hostSocket = tmp_path / "host.sock"
        self.piSocket = tmp_path / "pi.sock"
        self.device = tmp_path / "holo-input"
        os.mkfifo(self.device)
        self.host = HostProcess(self.config, tmp_path, self.hostModels, self.hostSocket)
        self.agent: asyncio.subprocess.Process | None = None

    async def StartAgent(self) -> None:
        command = [str(AGENT), "--config", str(self.configFile), "--name", "pi", "--models-dir", str(self.piModels), "--renderer-socket", str(self.piSocket), "--device", str(self.device)]
        self.agent = await asyncio.create_subprocess_exec(*command, stdout=asyncio.subprocess.DEVNULL, stderr=asyncio.subprocess.DEVNULL)

    async def StopAgent(self) -> None:
        if self.agent is not None and self.agent.returncode is None:
            self.agent.send_signal(signal.SIGTERM)
            await asyncio.wait_for(self.agent.wait(), WAIT_S)

    async def __aenter__(self) -> "World":
        await WaitUntil(lambda: self.host.HasLine("astrea-host listening"), WAIT_S)
        await self.StartAgent()
        await WaitUntil(lambda: self.host.HasLine("agent connected pi"), WAIT_S)
        return self

    async def __aexit__(self, *exc) -> None:
        await self.StopAgent()
        assert self.host.Stop() == 0, "a sanitizer build exits with a non-zero code on a memory error"

    async def Viewer(self, path: Path):
        return await WaitForSocket(path, WAIT_S)

    async def LastState(self, reader):
        return (await DrainStates(reader))[-1]

    async def OpenDevice(self) -> int:
        async def attempt():
            while True:
                try:
                    return os.open(self.device, os.O_WRONLY | os.O_NONBLOCK)
                except OSError:
                    await asyncio.sleep(0.02)

        return await asyncio.wait_for(attempt(), WAIT_S)

    async def HoldButton(self, descriptor: int, code: ButtonCode, seconds: float) -> None:
        def write(value: EventValue) -> None:
            os.write(descriptor, EncodeHoloEvent(InputEvent(InputSource.JOYSTICK, code, value, time.monotonic_ns())))

        write(EventValue.PRESS)
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            await asyncio.sleep(REPEAT_S)
            write(EventValue.REPEAT)
        write(EventValue.RELEASE)


def test_a_held_button_turns_both_viewers_to_the_same_yaw(pki, tmp_path):
    async def scenario():
        async with World(pki, tmp_path, {}) as world:
            hostReader, hostWriter = await world.Viewer(world.hostSocket)
            piReader, piWriter = await world.Viewer(world.piSocket)
            descriptor = await world.OpenDevice()
            await world.HoldButton(descriptor, ButtonCode.RIGHT, 0.4)
            await WaitUntil(lambda: world.host.HasLine("button from pi: right release"), WAIT_S)
            hostState = await world.LastState(hostReader)
            piState = await world.LastState(piReader)
            os.close(descriptor)
            hostWriter.close()
            piWriter.close()
            return hostState, piState

    hostState, piState = asyncio.run(scenario())
    assert 20.0 < hostState.yaw < 120.0
    assert hostState.yaw == piState.yaw


def test_keyboard_input_of_the_host_viewer_also_reaches_the_pi(pki, tmp_path):
    async def scenario():
        async with World(pki, tmp_path, {}) as world:
            piReader, piWriter = await world.Viewer(world.piSocket)
            hostReader, hostWriter = await world.Viewer(world.hostSocket)
            hostWriter.write(EncodeInput(RendererInput(InputKind.ACTION_PRESS, InputAction.TOGGLE_AUTO_ROTATE, 0.0)))
            state = await ReadUntil(piReader, lambda state: state.yaw > 3.0)
            hostWriter.close()
            piWriter.close()
            return state

    assert asyncio.run(scenario()).yaw > 3.0


def test_zoom_and_auto_rotation_buttons_change_the_shared_state(pki, tmp_path):
    async def scenario():
        async with World(pki, tmp_path, {}) as world:
            piReader, piWriter = await world.Viewer(world.piSocket)
            descriptor = await world.OpenDevice()
            await world.HoldButton(descriptor, ButtonCode.ZOOM_IN, 0.3)
            zoomed = await ReadUntil(piReader, lambda state: state.zoom > 1.1)
            os.write(descriptor, EncodeHoloEvent(InputEvent(InputSource.JOYSTICK, ButtonCode.AUTOROTATE, EventValue.PRESS, 1)))
            os.write(descriptor, EncodeHoloEvent(InputEvent(InputSource.JOYSTICK, ButtonCode.AUTOROTATE, EventValue.RELEASE, 2)))
            rotated = await ReadUntil(piReader, lambda state: state.yaw > 1.0)
            os.close(descriptor)
            piWriter.close()
            return zoomed, rotated

    zoomed, rotated = asyncio.run(scenario())
    assert zoomed.zoom > 1.1 and rotated.yaw > 1.0


def test_models_are_pushed_to_the_pi_when_its_agent_connects(pki, tmp_path):
    cup = os.urandom(5000) + b"glTF" * 1000
    bunny = b"bunny-model" * 3000

    async def scenario():
        async with World(pki, tmp_path, {"cup": cup, "bunny": bunny}) as world:
            piReader, piWriter = await world.Viewer(world.piSocket)
            await WaitUntil(lambda: {path.name for path in world.piModels.glob("*.glb")} == {"cup.glb", "bunny.glb"}, WAIT_S)
            state = await ReadUntil(piReader, lambda state: state.modelId == "bunny")
            piWriter.close()
            return state, {path.name: path.read_bytes() for path in world.piModels.glob("*.glb")}, world.host.Count("pushed model")

    state, installed, pushed = asyncio.run(scenario())
    assert installed == {"cup.glb": cup, "bunny.glb": bunny}
    assert pushed == 2
    assert state.modelId == "bunny"


def test_a_model_larger_than_one_chunk_and_an_empty_one_arrive_intact(pki, tmp_path):
    large = os.urandom(2_500_000)

    async def scenario():
        async with World(pki, tmp_path, {"large": large, "empty": b""}) as world:
            await WaitUntil(lambda: {path.name for path in world.piModels.glob("*.glb")} == {"large.glb", "empty.glb"}, WAIT_S)
            return {path.name: path.read_bytes() for path in world.piModels.glob("*.glb")}

    assert asyncio.run(scenario()) == {"large.glb": large, "empty.glb": b""}


def test_next_model_changes_the_model_on_both_viewers(pki, tmp_path):
    async def scenario():
        async with World(pki, tmp_path, {"a": b"1", "b": b"2"}) as world:
            hostReader, hostWriter = await world.Viewer(world.hostSocket)
            piReader, piWriter = await world.Viewer(world.piSocket)
            first = await ReadState(hostReader)
            hostWriter.write(EncodeInput(RendererInput(InputKind.ACTION_PRESS, InputAction.NEXT_MODEL, 0.0)))
            hostState = await ReadUntil(hostReader, lambda state: state.modelId == "b")
            piState = await ReadUntil(piReader, lambda state: state.modelId == "b")
            hostWriter.close()
            piWriter.close()
            return first, hostState, piState

    first, hostState, piState = asyncio.run(scenario())
    assert first.modelId == "a"
    assert hostState.modelId == piState.modelId == "b"


def test_losing_the_pi_while_a_button_is_held_stops_the_motion(pki, tmp_path):
    async def scenario():
        world = World(pki, tmp_path, {})
        async with world:
            hostReader, hostWriter = await world.Viewer(world.hostSocket)
            descriptor = await world.OpenDevice()
            os.write(descriptor, EncodeHoloEvent(InputEvent(InputSource.JOYSTICK, ButtonCode.RIGHT, EventValue.PRESS, 1)))
            await WaitUntil(lambda: world.host.HasLine("button from pi: right press"), WAIT_S)
            await world.StopAgent()
            await WaitUntil(lambda: world.host.HasLine("agent lost pi"), WAIT_S)
            await world.LastState(hostReader)
            stillMoving = await DrainStates(hostReader)
            os.close(descriptor)
            hostWriter.close()
            return stillMoving

    assert asyncio.run(scenario()) == []


def test_find_model_ids_lists_only_usable_glb_files_in_file_name_order(tmp_path):
    for name in ["cup.glb", "b.glb", "a.glb", "a-b.glb", ".hidden.glb", "with space.glb", "notes.txt", "x" * 40 + ".glb"]:
        (tmp_path / name).write_bytes(b"")
    (tmp_path / "folder.glb").mkdir()
    assert ListModelIds(tmp_path) == ["a-b", "a", "b", "cup"]
    assert ListModelIds(tmp_path / "missing") == []
