/* astrea-host: the permanent host service that keeps the hologram and the host viewer on the same camera.
 *
 * It owns the camera state and merges the keyboard and mouse of the host viewer, reported over the renderer's Unix
 * socket, with the button events of the Pi's device agent, received as INPUT_EVENT. Every new state goes to both
 * viewers, and the models in --models-dir are pushed to the Pi each time its agent connects. It listens on its own
 * port (`hub.device-port`), so it runs next to `astrea-dispatch`, which keeps the reconstruction hub on `hub.port`.
 *
 *   astrea-host --models-dir out/models --renderer-socket /tmp/astrea-viewer.sock
 *   renderer/build/renderer --mode viewer --up-axis z --model out/models/cup.glb --control-socket /tmp/astrea-viewer.sock
 *
 * The model ids are the file names without .glb and are read when the service starts, so a new model needs a restart.
 * Lines on standard output ("agent connected", "pushed model", "button ...") report what happens; --verbose adds the
 * network log on standard error. */
#include <dirent.h>
#include <errno.h>
#include <getopt.h>
#include <openssl/evp.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "agent-models.h"
#include "astrea-config.h"
#include "astrea-link.h"
#include "astrea-log.h"
#include "camera-control.h"
#include "holo-event.h"
#include "viewer-link.h"

#define MODEL_CHUNK_BYTES (1024 * 1024)
#define TICK_INTERVAL_NS (1000000000L / 60)
#define MAX_MODEL_FILES 256
#define MODEL_NAME_BYTES 64
#define MODEL_LIST_BYTES 2048
#define DEFAULT_SOCKET "/tmp/astrea-viewer.sock"

typedef char ModelName[MODEL_NAME_BYTES];

typedef struct {
    ClusterConfig config;
    Hub *hub;
    ViewerLink *viewer;
    const char *modelsDir;
    pthread_mutex_t mutex;
    CameraControl control;
    atomic_bool stopping;
} Host;

typedef struct {
    Host *host;
    unsigned peerId;
    char node[NODE_NAME_BYTES];
} SyncRequest;

static Host gHost;
static ModelName gFoundModels[MAX_MODEL_FILES];
static char gModelList[MODEL_LIST_BYTES];

static double NowS(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

static void Say(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void Say(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    printf("\n");
    fflush(stdout);
}

static int CompareNames(const void *left, const void *right) {
    return strcmp(left, right);
}

/* One model per `<id>.glb`, in file name order (so `a-b.glb` comes before `a.glb`). Files whose name is not a usable
 * id are skipped. */
static size_t FindModelIds(const char *directory, ModelName *ids, size_t capacity) {
    DIR *handle = opendir(directory);
    if (handle == NULL) return 0;
    size_t count = 0;
    const char *suffix = ".glb";
    size_t suffixLength = strlen(suffix);
    for (struct dirent *entry; (entry = readdir(handle)) != NULL && count < capacity;) {
        size_t length = strlen(entry->d_name);
        if (length <= suffixLength || length >= MODEL_NAME_BYTES || strcmp(entry->d_name + length - suffixLength, suffix) != 0) continue;
        char stem[MODEL_NAME_BYTES], path[1024];
        memcpy(stem, entry->d_name, length - suffixLength);
        stem[length - suffixLength] = '\0';
        struct stat info;
        snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name);
        if (!ModelIdIsUsable(stem) || stat(path, &info) != 0 || !S_ISREG(info.st_mode)) continue;
        memcpy(ids[count++], entry->d_name, length + 1);
    }
    closedir(handle);
    qsort(ids, count, sizeof(ModelName), CompareNames);
    for (size_t index = 0; index < count; index++) ids[index][strlen(ids[index]) - suffixLength] = '\0';
    return count;
}

static void ToControlState(const CameraState *state, ControlState *out) {
    memset(out, 0, sizeof(*out));
    out->yawDeg = (float)state->yawDeg;
    out->pitchDeg = (float)state->pitchDeg;
    out->zoom = (float)state->zoom;
    snprintf(out->modelId, sizeof(out->modelId), "%s", state->modelId);
}

static bool SendCameraState(Host *host, unsigned peerId, const CameraState *state) {
    MpWriter payload;
    MpWriterInit(&payload);
    MpMapHeader(&payload, 4);
    MpStr(&payload, "yaw");
    MpFloat64(&payload, state->yawDeg);
    MpStr(&payload, "pitch");
    MpFloat64(&payload, state->pitchDeg);
    MpStr(&payload, "zoom");
    MpFloat64(&payload, state->zoom);
    MpStr(&payload, "modelId");
    MpStr(&payload, state->modelId);
    bool sent = !payload.failed && HubSend(host->hub, peerId, MSG_CAMERA_STATE, payload.data, payload.size);
    MpWriterFree(&payload);
    return sent;
}

static int Agents(Host *host, PeerInfo *peers, int capacity) {
    PeerInfo all[MAX_PEERS];
    int total = HubSnapshot(host->hub, all, MAX_PEERS), count = 0;
    for (int index = 0; index < total && count < capacity; index++)
        if (all[index].role == ROLE_DEVICE_AGENT) peers[count++] = all[index];
    return count;
}

/* Everything that reads or sends a state does it under the one mutex, so the viewers and the Pi always see the
 * states in the order they were produced. Sending only queues bytes, so nothing blocks while it is held. */
static void EmitState(Host *host, const CameraState *state) {
    ControlState record;
    ToControlState(state, &record);
    ViewerLinkSend(host->viewer, &record);
    PeerInfo agents[MAX_PEERS];
    int count = Agents(host, agents, MAX_PEERS);
    for (int index = 0; index < count; index++) SendCameraState(host, agents[index].id, state);
}

static void *TickThread(void *argument) {
    Host *host = argument;
    struct timespec interval = {0, TICK_INTERVAL_NS};
    while (!atomic_load(&host->stopping)) {
        pthread_mutex_lock(&host->mutex);
        CameraState state;
        if (CameraPollEmission(&host->control, NowS(), &state)) EmitState(host, &state);
        pthread_mutex_unlock(&host->mutex);
        nanosleep(&interval, NULL);
    }
    return NULL;
}

static void SendSnapshotTo(Host *host, unsigned peerId) {
    CameraState state;
    pthread_mutex_lock(&host->mutex);
    CameraSnapshot(&host->control, &state);
    SendCameraState(host, peerId, &state);
    pthread_mutex_unlock(&host->mutex);
}

static bool Sha256Hex(const unsigned char *data, size_t length, char *out) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digestLength = 0;
    if (EVP_Digest(data, length, digest, &digestLength, EVP_sha256(), NULL) != 1 || digestLength != 32) return false;
    for (unsigned int index = 0; index < digestLength; index++) snprintf(out + 2 * index, 3, "%02x", digest[index]);
    return true;
}

static unsigned char *ReadWholeFile(const char *path, size_t *length) {
    FILE *file = fopen(path, "rb");
    if (file == NULL) return NULL;
    size_t capacity = 1 << 20, used = 0;
    unsigned char *data = malloc(capacity);
    while (data != NULL) {
        size_t got = fread(data + used, 1, capacity - used, file);
        used += got;
        if (used < capacity) break;
        unsigned char *grown = realloc(data, capacity * 2);
        if (grown == NULL) {
            free(data);
            data = NULL;
            break;
        }
        data = grown;
        capacity *= 2;
    }
    bool failed = ferror(file) != 0;
    fclose(file);
    if (failed) {
        free(data);
        return NULL;
    }
    *length = used;
    return data;
}

static bool SendModelChunk(Host *host, unsigned peerId, const char *modelId, size_t index, size_t count, size_t totalSize, const char *digest, const unsigned char *data, size_t length) {
    MpWriter payload;
    MpWriterInit(&payload);
    MpMapHeader(&payload, 7);
    MpStr(&payload, "modelId");
    MpStr(&payload, modelId);
    MpStr(&payload, "index");
    MpUint(&payload, index);
    MpStr(&payload, "count");
    MpUint(&payload, count);
    MpStr(&payload, "totalSize");
    MpUint(&payload, totalSize);
    MpStr(&payload, "sha256");
    MpStr(&payload, digest);
    MpStr(&payload, "compression");
    MpStr(&payload, "none");
    MpStr(&payload, "data");
    MpBin(&payload, data, length);
    bool sent = !payload.failed && HubSend(host->hub, peerId, MSG_MODEL_PUSH, payload.data, payload.size);
    MpWriterFree(&payload);
    return sent;
}

static bool PushModel(Host *host, unsigned peerId, const char *node, const char *modelId) {
    char path[1024], digest[65];
    snprintf(path, sizeof(path), "%s/%s.glb", host->modelsDir, modelId);
    size_t length = 0;
    unsigned char *data = ReadWholeFile(path, &length);
    if (data == NULL || !Sha256Hex(data, length, digest)) {
        LOG_WARN("cannot read the model '%s': %s", modelId, strerror(errno));
        free(data);
        return true;
    }
    size_t count = length == 0 ? 1 : (length + MODEL_CHUNK_BYTES - 1) / MODEL_CHUNK_BYTES;
    bool delivered = true;
    for (size_t index = 0; index < count && delivered; index++) {
        size_t start = index * MODEL_CHUNK_BYTES, size = length - start < MODEL_CHUNK_BYTES ? length - start : MODEL_CHUNK_BYTES;
        delivered = SendModelChunk(host, peerId, modelId, index, count, length, digest, data + start, size);
    }
    free(data);
    if (delivered) Say("pushed model %s to %s (%zu bytes)", modelId, node, length);
    return delivered;
}

/* What a freshly connected agent needs: the current view, then every model, then the view again. */
static void *SyncThread(void *argument) {
    SyncRequest *request = argument;
    Host *host = request->host;
    SendSnapshotTo(host, request->peerId);
    ModelName *ids = calloc(MAX_MODEL_FILES, sizeof(ModelName));
    size_t count = ids != NULL ? FindModelIds(host->modelsDir, ids, MAX_MODEL_FILES) : 0;
    bool reachable = true;
    for (size_t index = 0; index < count && reachable; index++) reachable = PushModel(host, request->peerId, request->node, ids[index]);
    if (reachable) SendSnapshotTo(host, request->peerId);
    free(ids);
    free(request);
    return NULL;
}

static void StartSync(Host *host, unsigned peerId, const char *node) {
    SyncRequest *request = calloc(1, sizeof(*request));
    if (request == NULL) return;
    request->host = host;
    request->peerId = peerId;
    snprintf(request->node, sizeof(request->node), "%s", node);
    pthread_t thread;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&thread, &attributes, SyncThread, request) != 0) free(request);
    pthread_attr_destroy(&attributes);
}

static const char *ButtonName(int code) {
    switch (code) {
        case HOLO_CODE_BTN_RIGHT: return "right";
        case HOLO_CODE_BTN_LEFT: return "left";
        case HOLO_CODE_BTN_ZOOM_IN: return "zoom-in";
        case HOLO_CODE_BTN_ZOOM_OUT: return "zoom-out";
        case HOLO_CODE_BTN_AUTOROTATE: return "autorotate";
        default: return "unknown";
    }
}

static const char *ValueName(int value) {
    return value == HOLO_VALUE_PRESS ? "press" : value == HOLO_VALUE_RELEASE ? "release" : "repeat";
}

static void OnPeerUp(Hub *hub, unsigned id, const char *node, Role role, const char *session, void *user) {
    (void)hub;
    (void)session;
    if (role != ROLE_DEVICE_AGENT) return;
    Say("agent connected %s", node);
    StartSync(user, id, node);
}

static void OnPeerDown(Hub *hub, unsigned id, const char *node, Role role, const char *reason, void *user) {
    (void)hub;
    (void)id;
    Host *host = user;
    if (role != ROLE_DEVICE_AGENT) return;
    Say("agent lost %s: %s", node, reason);
    PeerInfo agents[MAX_PEERS];
    pthread_mutex_lock(&host->mutex);
    if (Agents(host, agents, MAX_PEERS) == 0) CameraReleaseDevice(&host->control, INPUT_DEVICE_BUTTONS, NowS());
    pthread_mutex_unlock(&host->mutex);
}

static void OnMessage(Hub *hub, unsigned id, int type, const unsigned char *payload, size_t size, void *user) {
    Host *host = user;
    if (type != MSG_INPUT_EVENT) return;
    PeerInfo agents[MAX_PEERS];
    int count = Agents(host, agents, MAX_PEERS);
    bool fromAgent = false;
    char node[NODE_NAME_BYTES] = "";
    for (int index = 0; index < count; index++)
        if (agents[index].id == id) {
            fromAgent = true;
            snprintf(node, sizeof(node), "%s", agents[index].node);
        }
    int64_t source, code, value;
    if (!fromAgent || !MpGetInt(payload, size, "source", &source) || !MpGetInt(payload, size, "code", &code) || !MpGetInt(payload, size, "value", &value)) return;
    (void)hub;
    pthread_mutex_lock(&host->mutex);
    bool handled = CameraHandleButtonEvent(&host->control, (int)source, (int)code, (int)value, NowS());
    pthread_mutex_unlock(&host->mutex);
    if (value != HOLO_VALUE_REPEAT) Say("%s from %s: %s %s", handled ? "button" : "ignored button event", node, ButtonName((int)code), ValueName((int)value));
}

static void OnReject(Hub *hub, const char *reason, void *user) {
    (void)hub;
    (void)user;
    LOG_WARN("connection rejected: %s", reason);
}

static void OnViewerConnected(void *user) {
    Host *host = user;
    CameraState state;
    pthread_mutex_lock(&host->mutex);
    CameraSnapshot(&host->control, &state);
    ControlState record;
    ToControlState(&state, &record);
    ViewerLinkSend(host->viewer, &record);
    pthread_mutex_unlock(&host->mutex);
    Say("viewer connected");
}

static void OnViewerInput(const ControlInput *input, void *user) {
    Host *host = user;
    double nowS = NowS();
    pthread_mutex_lock(&host->mutex);
    if (input->kind == CONTROL_KIND_MOUSE_DELTA) {
        CameraApplyMouseDelta(&host->control, input->value, nowS);
    } else if (input->action < CONTROL_ACTION_YAW_LEFT || input->action > CONTROL_ACTION_NEXT_MODEL) {
        LOG_WARN("renderer sent an unknown action %d", input->action);
    } else if (input->kind == CONTROL_KIND_ACTION_PRESS) {
        CameraPressKey(&host->control, (CameraAction)input->action, nowS);
    } else {
        CameraReleaseKey(&host->control, (CameraAction)input->action, nowS);
    }
    pthread_mutex_unlock(&host->mutex);
}

static void OnViewerDisconnected(void *user) {
    Host *host = user;
    pthread_mutex_lock(&host->mutex);
    CameraReleaseDevice(&host->control, INPUT_DEVICE_KEYBOARD, NowS());
    pthread_mutex_unlock(&host->mutex);
    Say("viewer disconnected");
}

static void *ServeThread(void *argument) {
    HubServe(argument);
    return NULL;
}

static void OnSignal(int signalNumber) {
    (void)signalNumber;
    atomic_store(&gHost.stopping, true);
}

static void Usage(const char *program) {
    fprintf(stderr, "usage: %s [--config FILE] [--models-dir DIR] [--renderer-socket PATH] [--models ID,ID...] [--prefer-chacha20] [--verbose]\n       %s --models-dir DIR --list-models\n", program, program);
}

static size_t SplitModelList(char *list, const char **ids, size_t capacity) {
    size_t count = 0;
    for (char *id = strtok(list, ","); id != NULL && count < capacity; id = strtok(NULL, ",")) ids[count++] = id;
    return count;
}

int main(int argc, char **argv) {
    enum { OPT_CONFIG = 'c', OPT_MODELS_DIR = 'd', OPT_SOCKET = 's', OPT_MODELS = 'm', OPT_CHACHA = 'p', OPT_VERBOSE = 'v', OPT_LIST = 'l' };
    static const struct option options[] = {{"config", 1, 0, OPT_CONFIG}, {"models-dir", 1, 0, OPT_MODELS_DIR}, {"renderer-socket", 1, 0, OPT_SOCKET}, {"models", 1, 0, OPT_MODELS},
                                            {"prefer-chacha20", 0, 0, OPT_CHACHA}, {"verbose", 0, 0, OPT_VERBOSE}, {"list-models", 0, 0, OPT_LIST}, {0, 0, 0, 0}};
    Host *host = &gHost;
    const char *configPath = "config.toml", *socketPath = DEFAULT_SOCKET;
    bool hasModelList = false;
    bool preferChacha = false, listOnly = false;
    host->modelsDir = "out/models";
    int option;
    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        switch (option) {
            case OPT_CONFIG: configPath = optarg; break;
            case OPT_MODELS_DIR: host->modelsDir = optarg; break;
            case OPT_SOCKET: socketPath = optarg; break;
            case OPT_MODELS: snprintf(gModelList, sizeof(gModelList), "%s", optarg); hasModelList = true; break;
            case OPT_CHACHA: preferChacha = true; break;
            case OPT_VERBOSE: gLogVerbose = true; break;
            case OPT_LIST: listOnly = true; break;
            default: Usage(argv[0]); return 2;
        }
    }
    const char *ids[MAX_MODEL_FILES];
    size_t idCount = 0;
    if (hasModelList) {
        idCount = SplitModelList(gModelList, ids, MAX_MODEL_FILES);
    } else {
        size_t foundCount = FindModelIds(host->modelsDir, gFoundModels, MAX_MODEL_FILES);
        for (size_t index = 0; index < foundCount; index++) ids[idCount++] = gFoundModels[index];
    }
    if (listOnly) {
        for (size_t index = 0; index < idCount; index++) puts(ids[index]);
        return 0;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, OnSignal);
    signal(SIGTERM, OnSignal);
    char error[256];
    if (!ConfigLoad(configPath, &host->config, error, sizeof(error))) {
        fprintf(stderr, "astrea-host: %s\n", error);
        return 2;
    }
    pthread_mutex_init(&host->mutex, NULL);
    CameraControlInit(&host->control, ids, idCount, NowS(), BUTTON_HOLD_TIMEOUT_S, MAX_EMIT_HZ);
    ViewerCallbacks viewerCallbacks = {OnViewerConnected, OnViewerInput, OnViewerDisconnected};
    host->viewer = ViewerLinkStart(socketPath, viewerCallbacks, host, error, sizeof(error));
    if (host->viewer == NULL) {
        fprintf(stderr, "astrea-host: %s\n", error);
        return 2;
    }
    HubCallbacks callbacks = {OnPeerUp, OnPeerDown, OnMessage, NULL, OnReject};
    host->hub = HubCreate(&host->config, host->config.hubDevicePort, preferChacha, callbacks, host, error, sizeof(error));
    if (host->hub == NULL || !HubListen(host->hub, error, sizeof(error))) {
        fprintf(stderr, "astrea-host: %s\n", error);
        ViewerLinkStop(host->viewer);
        return 2;
    }
    pthread_t serveThread, tickThread;
    pthread_create(&serveThread, NULL, ServeThread, host->hub);
    pthread_create(&tickThread, NULL, TickThread, host);
    char names[2048] = "";
    for (size_t index = 0; index < idCount; index++) snprintf(names + strlen(names), sizeof(names) - strlen(names), "%s%s", index > 0 ? ", " : "", ids[index]);
    Say("astrea-host listening on %s:%d; viewer socket %s; models: %s", host->config.hubBindAddress, host->config.hubDevicePort, socketPath, idCount > 0 ? names : "none");
    while (!atomic_load(&host->stopping)) usleep(100000);
    HubStop(host->hub);
    pthread_join(serveThread, NULL);
    pthread_join(tickThread, NULL);
    HubDestroy(host->hub);
    ViewerLinkStop(host->viewer);
    return 0;
}
