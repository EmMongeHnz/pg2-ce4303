"""Drives the C camera logic (`host/service/camera-replay`) with explicit times, with the interface the Python class had."""

import subprocess
from enum import Enum
from pathlib import Path

from astrea_common.messages import CameraState, InputEvent
from astrea_common.net_daemon import FindProgram

HOST_DIRECTORY = Path(__file__).resolve().parents[2] / "host" / "service"
BUTTON_HOLD_TIMEOUT_S = 0.3
MAX_EMIT_HZ = 60.0


class CameraAction(Enum):
    YAW_LEFT = "yaw-left"
    YAW_RIGHT = "yaw-right"
    ZOOM_IN = "zoom-in"
    ZOOM_OUT = "zoom-out"
    TOGGLE_AUTO_ROTATE = "toggle-auto-rotate"
    NEXT_MODEL = "next-model"


class InputDevice(Enum):
    KEYBOARD = "keyboard"
    BUTTONS = "buttons"


def ReplayProgram() -> Path:
    return FindProgram("camera-replay", "ASTREA_CAMERA_REPLAY", HOST_DIRECTORY)


def ModelsArgument(modelIds: tuple[str, ...]) -> str:
    return ",".join(modelIds) if modelIds else "-"


class CameraControl:
    instances: list["CameraControl"] = []

    def __init__(self, modelIds: tuple[str, ...] = (), startS: float = 0.0, buttonHoldTimeoutS: float = BUTTON_HOLD_TIMEOUT_S, maxEmitHz: float = MAX_EMIT_HZ) -> None:
        self._process = subprocess.Popen([str(ReplayProgram())], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
        CameraControl.instances.append(self)
        self._Ask(f"new {startS!r} {buttonHoldTimeoutS!r} {maxEmitHz!r} {ModelsArgument(modelIds)}")

    def Close(self) -> int:
        if self._process.poll() is None:
            self._process.stdin.close()
            self._process.wait(10)
        self._process.stdout.close()
        return self._process.returncode

    def _Ask(self, command: str) -> str:
        self._process.stdin.write(command + "\n")
        self._process.stdin.flush()
        answer = self._process.stdout.readline().strip()
        assert not answer.startswith("error"), f"{command!r}: {answer}"
        return answer

    @staticmethod
    def _ParseState(line: str) -> CameraState:
        _, yaw, pitch, zoom, *modelId = line.split(" ")
        return CameraState(float(yaw), float(pitch), float(zoom), modelId[0] if modelId else "")

    @property
    def autoRotate(self) -> bool:
        return self._Ask("auto-rotate") == "auto 1"

    def Snapshot(self) -> CameraState:
        return self._ParseState(self._Ask("snapshot"))

    def PollEmission(self, nowS: float) -> CameraState | None:
        answer = self._Ask(f"poll {nowS!r}")
        return None if answer == "none" else self._ParseState(answer)

    def SetModels(self, modelIds: tuple[str, ...]) -> None:
        self._Ask(f"set-models {ModelsArgument(modelIds)}")

    def PressKey(self, action: CameraAction, nowS: float) -> None:
        self._Ask(f"key-press {action.value} {nowS!r}")

    def ReleaseKey(self, action: CameraAction, nowS: float) -> None:
        self._Ask(f"key-release {action.value} {nowS!r}")

    def ApplyMouseDelta(self, deltaXPx: float, nowS: float) -> None:
        self._Ask(f"mouse {deltaXPx!r} {nowS!r}")

    def HandleButtonEvent(self, event: InputEvent, nowS: float) -> bool:
        return self._Ask(f"button {event.source} {event.code} {event.value} {nowS!r}") == "handled 1"

    def ReleaseDevice(self, device: InputDevice, nowS: float) -> None:
        self._Ask(f"release-device {device.value} {nowS!r}")
