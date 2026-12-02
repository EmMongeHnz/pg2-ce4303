#include "camera-control.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "holo-event.h"

static bool IsContinuous(CameraAction action) {
    return action == CAMERA_ACTION_YAW_LEFT || action == CAMERA_ACTION_YAW_RIGHT || action == CAMERA_ACTION_ZOOM_IN || action == CAMERA_ACTION_ZOOM_OUT;
}

static double ClampZoom(double zoom) {
    return fmin(fmax(zoom, MIN_ZOOM), MAX_ZOOM);
}

/* Python's modulo: the result takes the sign of the divisor, which fmod does not do. */
static double WrapDegrees(double degrees) {
    double wrapped = fmod(degrees, 360.0);
    if (wrapped == 0.0) return 0.0;
    return wrapped < 0.0 ? wrapped + 360.0 : wrapped;
}

static void CopyModels(CameraControl *control, const char *const *modelIds, size_t modelCount) {
    control->modelCount = modelCount < CAMERA_MAX_MODELS ? modelCount : CAMERA_MAX_MODELS;
    for (size_t index = 0; index < control->modelCount; index++) snprintf(control->models[index], CONTROL_MODEL_ID_BYTES, "%s", modelIds[index]);
}

void CameraControlInit(CameraControl *control, const char *const *modelIds, size_t modelCount, double startS, double buttonHoldTimeoutS, double maxEmitHz) {
    memset(control, 0, sizeof(*control));
    control->yawDeg = DEFAULT_YAW_DEG;
    control->zoom = DEFAULT_ZOOM;
    CopyModels(control, modelIds, modelCount);
    control->buttonHoldTimeoutS = buttonHoldTimeoutS;
    control->minEmitIntervalS = 1.0 / maxEmitHz;
    control->lastUpdateS = startS;
    control->changedSinceEmit = true;
}

void CameraSnapshot(const CameraControl *control, CameraState *state) {
    state->yawDeg = control->yawDeg;
    state->pitchDeg = DEFAULT_PITCH_DEG;
    state->zoom = control->zoom;
    snprintf(state->modelId, sizeof(state->modelId), "%s", control->modelCount > 0 ? control->models[control->modelIndex] : "");
}

static int HeldCount(const CameraControl *control, CameraAction action) {
    int count = 0;
    for (int device = 0; device < INPUT_DEVICE_COUNT; device++) count += control->holds[device][action].held ? 1 : 0;
    return count;
}

static void SetOrbit(CameraControl *control, double yawDeg, double zoom) {
    double wrappedYaw = WrapDegrees(yawDeg), clampedZoom = ClampZoom(zoom);
    if (wrappedYaw == control->yawDeg && clampedZoom == control->zoom) return;
    control->yawDeg = wrappedYaw;
    control->zoom = clampedZoom;
    control->changedSinceEmit = true;
}

static void Integrate(CameraControl *control, double durationS) {
    int yawRate = HeldCount(control, CAMERA_ACTION_YAW_RIGHT) - HeldCount(control, CAMERA_ACTION_YAW_LEFT);
    int zoomRate = HeldCount(control, CAMERA_ACTION_ZOOM_IN) - HeldCount(control, CAMERA_ACTION_ZOOM_OUT);
    double autoYawDegPerS = control->autoRotate ? HOLOGRAM_AUTO_ROTATE_DEG_PER_S : 0.0;
    SetOrbit(control, control->yawDeg + (yawRate * KEY_YAW_DEG_PER_S + autoYawDegPerS) * durationS, control->zoom * pow(1.0 + KEY_ZOOM_PER_S * durationS, zoomRate));
}

static void DropExpiredHolds(CameraControl *control, double atS) {
    for (int device = 0; device < INPUT_DEVICE_COUNT; device++)
        for (int action = 0; action < CAMERA_ACTION_COUNT; action++) {
            Hold *hold = &control->holds[device][action];
            if (hold->held && hold->hasDeadline && hold->deadlineS <= atS) memset(hold, 0, sizeof(*hold));
        }
}

static double NextDeadlineS(const CameraControl *control) {
    double next = INFINITY;
    for (int device = 0; device < INPUT_DEVICE_COUNT; device++)
        for (int action = 0; action < CAMERA_ACTION_COUNT; action++) {
            const Hold *hold = &control->holds[device][action];
            if (hold->held && hold->hasDeadline && hold->deadlineS < next) next = hold->deadlineS;
        }
    return next;
}

/* Integrates segment by segment up to each hold deadline, so a hold that expires in the middle of a step stops
 * contributing exactly there. */
static void AdvanceTo(CameraControl *control, double nowS) {
    double cursorS = control->lastUpdateS;
    while (cursorS < nowS) {
        DropExpiredHolds(control, cursorS);
        double segmentEndS = fmin(nowS, NextDeadlineS(control));
        Integrate(control, segmentEndS - cursorS);
        cursorS = segmentEndS;
    }
    control->lastUpdateS = fmax(control->lastUpdateS, nowS);
}

bool CameraPollEmission(CameraControl *control, double nowS, CameraState *state) {
    AdvanceTo(control, nowS);
    if (!control->changedSinceEmit) return false;
    if (control->hasEmitted && nowS - control->lastEmitS < control->minEmitIntervalS) return false;
    control->hasEmitted = true;
    control->lastEmitS = nowS;
    control->changedSinceEmit = false;
    CameraSnapshot(control, state);
    return true;
}

void CameraSetModels(CameraControl *control, const char *const *modelIds, size_t modelCount) {
    CameraState current;
    CameraSnapshot(control, &current);
    CopyModels(control, modelIds, modelCount);
    control->modelIndex = 0;
    for (size_t index = 0; index < control->modelCount; index++)
        if (strcmp(control->models[index], current.modelId) == 0) control->modelIndex = index;
    control->changedSinceEmit = true;
}

static void Trigger(CameraControl *control, CameraAction action) {
    if (action == CAMERA_ACTION_TOGGLE_AUTO_ROTATE) {
        control->autoRotate = !control->autoRotate;
    } else if (action == CAMERA_ACTION_NEXT_MODEL && control->modelCount > 0) {
        control->modelIndex = (control->modelIndex + 1) % control->modelCount;
        control->changedSinceEmit = true;
    }
}

static bool IsKnownAction(int action) {
    return action >= CAMERA_ACTION_YAW_LEFT && action < CAMERA_ACTION_COUNT;
}

void CameraPressKey(CameraControl *control, CameraAction action, double nowS) {
    if (!IsKnownAction(action)) return;
    AdvanceTo(control, nowS);
    if (IsContinuous(action)) {
        Hold *hold = &control->holds[INPUT_DEVICE_KEYBOARD][action];
        hold->held = true;
        hold->hasDeadline = false;
    } else {
        Trigger(control, action);
    }
}

void CameraReleaseKey(CameraControl *control, CameraAction action, double nowS) {
    if (!IsKnownAction(action)) return;
    AdvanceTo(control, nowS);
    memset(&control->holds[INPUT_DEVICE_KEYBOARD][action], 0, sizeof(Hold));
}

void CameraApplyMouseDelta(CameraControl *control, double deltaXPx, double nowS) {
    AdvanceTo(control, nowS);
    SetOrbit(control, control->yawDeg - deltaXPx * MOUSE_DEG_PER_PX, control->zoom);
}

static bool ButtonAction(int source, int code, int value, CameraAction *action) {
    if (source != HOLO_SOURCE_JOYSTICK) return false;
    if (value != HOLO_VALUE_RELEASE && value != HOLO_VALUE_PRESS && value != HOLO_VALUE_REPEAT) return false;
    switch (code) {
        case HOLO_CODE_BTN_RIGHT: *action = CAMERA_ACTION_YAW_RIGHT; return true;
        case HOLO_CODE_BTN_LEFT: *action = CAMERA_ACTION_YAW_LEFT; return true;
        case HOLO_CODE_BTN_ZOOM_IN: *action = CAMERA_ACTION_ZOOM_IN; return true;
        case HOLO_CODE_BTN_ZOOM_OUT: *action = CAMERA_ACTION_ZOOM_OUT; return true;
        case HOLO_CODE_BTN_AUTOROTATE: *action = CAMERA_ACTION_TOGGLE_AUTO_ROTATE; return true;
        default: return false;
    }
}

bool CameraHandleButtonEvent(CameraControl *control, int source, int code, int value, double nowS) {
    CameraAction action;
    if (!ButtonAction(source, code, value, &action)) return false;
    AdvanceTo(control, nowS);
    Hold *hold = &control->holds[INPUT_DEVICE_BUTTONS][action];
    if (value == HOLO_VALUE_RELEASE) {
        memset(hold, 0, sizeof(*hold));
    } else if (IsContinuous(action)) {
        hold->held = true;
        hold->hasDeadline = true;
        hold->deadlineS = nowS + control->buttonHoldTimeoutS;
    } else if (value == HOLO_VALUE_PRESS) {
        Trigger(control, action);
    }
    return true;
}

void CameraReleaseDevice(CameraControl *control, InputDevice device, double nowS) {
    AdvanceTo(control, nowS);
    memset(control->holds[device], 0, sizeof(control->holds[device]));
}
