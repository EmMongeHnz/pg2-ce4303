/* Host camera state: merges keyboard, mouse and GPIO button input into the one state both viewers show.
 *
 * It does no I/O and reads no clock: callers pass the time of every call, so the behaviour is deterministic.
 * Contributions from all input devices add up, and the automatic rotation adds to the manual yaw. Not thread safe:
 * the host service guards it with one mutex. The constants mirror `renderer/src/orbit-camera.c` and
 * `renderer/src/options.c`; tests/unit/test_camera_control.py keeps them equal. */
#ifndef CAMERA_CONTROL_H
#define CAMERA_CONTROL_H

#include <stdbool.h>
#include <stddef.h>

#include "control-protocol.h"

#define DEFAULT_PITCH_DEG 20.0
#define MIN_ZOOM 0.4
#define MAX_ZOOM 3.0
#define KEY_YAW_DEG_PER_S 90.0
#define KEY_ZOOM_PER_S 1.0
#define MOUSE_DEG_PER_PX 0.3
#define HOLOGRAM_AUTO_ROTATE_DEG_PER_S 20.0

#define DEFAULT_YAW_DEG 0.0
#define DEFAULT_ZOOM 1.0
#define MAX_EMIT_HZ 60.0
/* The driver repeats a held button every few milliseconds; the hold ends when the repeats stop, so a lost release
 * event cannot leave the camera moving. It must exceed the driver's repeat period by a safe margin. */
#define BUTTON_HOLD_TIMEOUT_S 0.3

#define CAMERA_MAX_MODELS 256

/* The values are those of the renderer's control protocol (CONTROL_ACTION_*). */
typedef enum {
    CAMERA_ACTION_YAW_LEFT = CONTROL_ACTION_YAW_LEFT,
    CAMERA_ACTION_YAW_RIGHT = CONTROL_ACTION_YAW_RIGHT,
    CAMERA_ACTION_ZOOM_IN = CONTROL_ACTION_ZOOM_IN,
    CAMERA_ACTION_ZOOM_OUT = CONTROL_ACTION_ZOOM_OUT,
    CAMERA_ACTION_TOGGLE_AUTO_ROTATE = CONTROL_ACTION_TOGGLE_AUTO_ROTATE,
    CAMERA_ACTION_NEXT_MODEL = CONTROL_ACTION_NEXT_MODEL,
    CAMERA_ACTION_COUNT = CONTROL_ACTION_NEXT_MODEL + 1,
} CameraAction;

typedef enum { INPUT_DEVICE_KEYBOARD, INPUT_DEVICE_BUTTONS, INPUT_DEVICE_COUNT } InputDevice;

typedef struct {
    double yawDeg;
    double pitchDeg;
    double zoom;
    char modelId[CONTROL_MODEL_ID_BYTES];
} CameraState;

typedef struct {
    bool held;
    bool hasDeadline;
    double deadlineS;
} Hold;

typedef struct {
    double yawDeg;
    double zoom;
    bool autoRotate;
    char models[CAMERA_MAX_MODELS][CONTROL_MODEL_ID_BYTES];
    size_t modelCount;
    size_t modelIndex;
    double buttonHoldTimeoutS;
    double minEmitIntervalS;
    Hold holds[INPUT_DEVICE_COUNT][CAMERA_ACTION_COUNT];
    double lastUpdateS;
    bool hasEmitted;
    double lastEmitS;
    bool changedSinceEmit;
} CameraControl;

void CameraControlInit(CameraControl *control, const char *const *modelIds, size_t modelCount, double startS, double buttonHoldTimeoutS, double maxEmitHz);
void CameraSnapshot(const CameraControl *control, CameraState *state);
/* The state to send, or false when nothing changed or the last emission was too recent. */
bool CameraPollEmission(CameraControl *control, double nowS, CameraState *state);
void CameraSetModels(CameraControl *control, const char *const *modelIds, size_t modelCount);
void CameraPressKey(CameraControl *control, CameraAction action, double nowS);
void CameraReleaseKey(CameraControl *control, CameraAction action, double nowS);
void CameraApplyMouseDelta(CameraControl *control, double deltaXPx, double nowS);
/* False when the event is not one the camera uses (another source, an unknown code or value). */
bool CameraHandleButtonEvent(CameraControl *control, int source, int code, int value, double nowS);
void CameraReleaseDevice(CameraControl *control, InputDevice device, double nowS);

#endif
