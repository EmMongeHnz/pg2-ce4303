/* camera-replay: drives CameraControl from commands on standard input, one per line, and prints one line per command.
 * It exists so the tests can check the camera logic with explicit times, without clocks or sockets.
 *
 *   new START HOLD_TIMEOUT_S MAX_EMIT_HZ MODELS|-    start a camera (MODELS is a comma separated list)
 *   key-press ACTION T / key-release ACTION T         ACTION: yaw-left yaw-right zoom-in zoom-out toggle-auto-rotate next-model
 *   mouse DELTA_X T
 *   button SOURCE CODE VALUE T                        prints "handled 0|1"
 *   release-device keyboard|buttons T
 *   poll T                                            prints the state, or "none"
 *   snapshot                                          prints the state
 *   auto-rotate                                       prints "auto 0|1"
 *   set-models MODELS|-
 *
 * A state is printed as "state YAW PITCH ZOOM MODEL_ID" with 17 significant digits. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "camera-control.h"

static CameraControl gControl;

static const struct {
    const char *name;
    CameraAction action;
} ACTIONS[] = {{"yaw-left", CAMERA_ACTION_YAW_LEFT}, {"yaw-right", CAMERA_ACTION_YAW_RIGHT}, {"zoom-in", CAMERA_ACTION_ZOOM_IN}, {"zoom-out", CAMERA_ACTION_ZOOM_OUT},
               {"toggle-auto-rotate", CAMERA_ACTION_TOGGLE_AUTO_ROTATE}, {"next-model", CAMERA_ACTION_NEXT_MODEL}};

static bool ActionNamed(const char *name, CameraAction *action) {
    for (size_t index = 0; index < sizeof(ACTIONS) / sizeof(ACTIONS[0]); index++)
        if (strcmp(ACTIONS[index].name, name) == 0) {
            *action = ACTIONS[index].action;
            return true;
        }
    return false;
}

static size_t SplitModels(char *text, const char **ids, size_t capacity) {
    size_t count = 0;
    if (strcmp(text, "-") == 0) return 0;
    for (char *id = strtok(text, ","); id != NULL && count < capacity; id = strtok(NULL, ",")) ids[count++] = id;
    return count;
}

static void PrintState(const CameraState *state) {
    printf("state %.17g %.17g %.17g %s\n", state->yawDeg, state->pitchDeg, state->zoom, state->modelId);
}

static void Handle(char *line) {
    char command[32] = "", word[64] = "", models[1024] = "";
    double time = 0.0, first = 0.0, second = 0.0, third = 0.0;
    int source, code, value;
    CameraAction action;
    CameraState state;
    const char *ids[CAMERA_MAX_MODELS];
    if (sscanf(line, "%31s", command) != 1) return;
    if (strcmp(command, "new") == 0 && sscanf(line, "%*s %lf %lf %lf %1023s", &first, &second, &third, models) == 4) {
        CameraControlInit(&gControl, ids, SplitModels(models, ids, CAMERA_MAX_MODELS), first, second, third);
        puts("ok");
    } else if ((strcmp(command, "key-press") == 0 || strcmp(command, "key-release") == 0) && sscanf(line, "%*s %63s %lf", word, &time) == 2 && ActionNamed(word, &action)) {
        if (command[4] == 'p') CameraPressKey(&gControl, action, time);
        else CameraReleaseKey(&gControl, action, time);
        puts("ok");
    } else if (strcmp(command, "mouse") == 0 && sscanf(line, "%*s %lf %lf", &first, &time) == 2) {
        CameraApplyMouseDelta(&gControl, first, time);
        puts("ok");
    } else if (strcmp(command, "button") == 0 && sscanf(line, "%*s %d %d %d %lf", &source, &code, &value, &time) == 4) {
        printf("handled %d\n", CameraHandleButtonEvent(&gControl, source, code, value, time) ? 1 : 0);
    } else if (strcmp(command, "release-device") == 0 && sscanf(line, "%*s %63s %lf", word, &time) == 2) {
        CameraReleaseDevice(&gControl, strcmp(word, "keyboard") == 0 ? INPUT_DEVICE_KEYBOARD : INPUT_DEVICE_BUTTONS, time);
        puts("ok");
    } else if (strcmp(command, "poll") == 0 && sscanf(line, "%*s %lf", &time) == 1) {
        if (CameraPollEmission(&gControl, time, &state)) PrintState(&state);
        else puts("none");
    } else if (strcmp(command, "snapshot") == 0) {
        CameraSnapshot(&gControl, &state);
        PrintState(&state);
    } else if (strcmp(command, "auto-rotate") == 0) {
        printf("auto %d\n", gControl.autoRotate ? 1 : 0);
    } else if (strcmp(command, "set-models") == 0 && sscanf(line, "%*s %1023s", models) == 1) {
        CameraSetModels(&gControl, ids, SplitModels(models, ids, CAMERA_MAX_MODELS));
        puts("ok");
    } else {
        puts("error unknown command");
    }
    fflush(stdout);
}

int main(void) {
    CameraControlInit(&gControl, NULL, 0, 0.0, BUTTON_HOLD_TIMEOUT_S, MAX_EMIT_HZ);
    char line[1200];
    while (fgets(line, sizeof(line), stdin) != NULL) Handle(line);
    return 0;
}
