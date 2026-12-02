/* astrea-worker: fuses the views it is assigned into a partial TSDF volume and returns its blocks.
 *
 *   astrea-worker --name NODE [--config config.toml] [--max-grid-mib N] [--prefer-chacha20] [--verbose]
 *
 * It dials the hub over the TLS 1.3 link of the net library, receives JOB_ASSIGN parts, and answers each finished job
 * with JOB_RESULT parts. One job runs at a time: a job that arrives while another is computing (for instance one left
 * over from a coordinator that died) waits its turn. The fusion runs in its own thread so the link keeps answering
 * heartbeats, and a job whose grid does not fit in memory is refused with an error result instead of being attempted.
 * `--prefer-chacha20` offers ChaCha20-Poly1305 first, for the Pi, which has no AES instructions. */
#include <errno.h>
#include <getopt.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "astrea-config.h"
#include "astrea-link.h"
#include "astrea-log.h"
#include "job-codec.h"

#define MEMORY_SHARE_FOR_VOLUME 0.35
#define FALLBACK_MAX_GRID_BYTES (1024ull * 1024ull * 1024ull)
#define MIB (1024.0 * 1024.0)

typedef struct QueuedJob {
    AssignedJob job;
    unsigned linkId;
    struct QueuedJob *next;
} QueuedJob;

typedef struct {
    Node *node;
    uint64_t maxGridBytes;
    double debugDelayS;
    AssignAssembler assembler;
    pthread_mutex_t mutex;
    pthread_cond_t wake;
    QueuedJob *head, *tail;
    atomic_bool stopping;
    atomic_ulong jobsDone;
} Worker;

static Worker gWorker;

static double Now(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec * 1e-9;
}

/* About a third of the memory available now. Measured: a worker peaks at ~2.2x the volume size (integration
 * temporaries plus the encoded blocks), so a larger share would exhaust the machine. */
static uint64_t DefaultMaxGridBytes(void) {
    FILE *file = fopen("/proc/meminfo", "r");
    char line[256];
    unsigned long long availableKb;
    uint64_t limit = FALLBACK_MAX_GRID_BYTES;
    while (file != NULL && fgets(line, sizeof(line), file) != NULL) {
        if (sscanf(line, "MemAvailable: %llu kB", &availableKb) == 1) {
            limit = (uint64_t)((double)availableKb * 1024.0 * MEMORY_SHARE_FOR_VOLUME);
            break;
        }
    }
    if (file != NULL) fclose(file);
    return limit;
}

static bool SendPart(const unsigned char *payload, size_t size, void *user) {
    return NodeSend(((Worker *)user)->node, MSG_JOB_RESULT, payload, size);
}

static bool StillOnLink(Worker *worker, unsigned linkId) {
    unsigned current;
    char hubNode[NODE_NAME_BYTES], session[96];
    return NodeCurrent(worker->node, &current, hubNode, sizeof(hubNode), session, sizeof(session)) && current == linkId;
}

static void ReplyError(Worker *worker, const char *jobId, const char *message) {
    if (!SendErrorResult(jobId, message, SendPart, worker)) LOG_WARN("could not return the error of %s", jobId);
}

typedef struct {
    EncodedBlockList *list;
    atomic_bool *stopping;
} BlockCollector;

static bool CollectBlock(const VolumeBlock *block, void *user) {
    BlockCollector *collector = user;
    return !atomic_load(collector->stopping) && EncodedBlocksAdd(collector->list, block);
}

static bool FuseAllViews(Worker *worker, const AssignedJob *job, Volume *volume, double *keptPercent, uint32_t *viewIndices) {
    for (size_t position = 0; position < job->viewCount; position++) {
        if (atomic_load(&worker->stopping)) return false;
        if (!FuseView(volume, &job->views[position], &job->params, &job->fusion, &keptPercent[position])) return false;
        viewIndices[position] = job->views[position].index;
    }
    return true;
}

static void ProcessJob(Worker *worker, QueuedJob *queued) {
    AssignedJob *job = &queued->job;
    if (GridMemoryBytes(&job->grid) > worker->maxGridBytes) {
        char message[160];
        snprintf(message, sizeof(message), "grid needs %.0f MiB, this worker allows %.0f MiB", (double)GridMemoryBytes(&job->grid) / MIB, (double)worker->maxGridBytes / MIB);
        ReplyError(worker, job->jobId, message);
        return;
    }
    if (worker->debugDelayS > 0) usleep((useconds_t)(worker->debugDelayS * 1e6));
    Volume volume;
    double *keptPercent = calloc(job->viewCount > 0 ? job->viewCount : 1, sizeof(double));
    uint32_t *viewIndices = calloc(job->viewCount > 0 ? job->viewCount : 1, sizeof(uint32_t));
    EncodedBlockList blocks;
    EncodedBlocksInit(&blocks);
    double started = Now();
    if (keptPercent == NULL || viewIndices == NULL || !VolumeInit(&volume, &job->grid, job->fusion.truncationMm)) {
        ReplyError(worker, job->jobId, "MemoryError: cannot allocate the volume");
    } else {
        BlockCollector collector = {&blocks, &worker->stopping};
        bool fused = FuseAllViews(worker, job, &volume, keptPercent, viewIndices);
        double fusionSeconds = Now() - started;
        bool encoded = fused && VolumeForEachBlock(&volume, DEFAULT_TILE_VOXELS, CollectBlock, &collector);
        VolumeFree(&volume);
        if (!encoded) {
            if (!atomic_load(&worker->stopping)) ReplyError(worker, job->jobId, "RuntimeError: the fusion failed");
        } else if (!StillOnLink(worker, queued->linkId)) {
            LOG_WARN("the link of job %s is gone, its result is dropped", job->jobId);
        } else {
            atomic_fetch_add(&worker->jobsDone, 1);
            LOG_INFO("job %s: %zu views fused in %.1f s, %zu blocks", job->jobId, job->viewCount, fusionSeconds, blocks.count);
            if (!SendResultParts(job->jobId, fusionSeconds, viewIndices, keptPercent, job->viewCount, &blocks, SendPart, worker)) LOG_WARN("could not return the result of %s", job->jobId);
        }
    }
    EncodedBlocksFree(&blocks);
    free(keptPercent);
    free(viewIndices);
}

static QueuedJob *WaitForJob(Worker *worker) {
    pthread_mutex_lock(&worker->mutex);
    while (worker->head == NULL && !atomic_load(&worker->stopping)) pthread_cond_wait(&worker->wake, &worker->mutex);
    QueuedJob *queued = worker->head;
    if (queued != NULL) {
        worker->head = queued->next;
        if (worker->head == NULL) worker->tail = NULL;
    }
    pthread_mutex_unlock(&worker->mutex);
    return queued;
}

static void *JobThread(void *argument) {
    Worker *worker = argument;
    QueuedJob *queued;
    while ((queued = WaitForJob(worker)) != NULL) {
        ProcessJob(worker, queued);
        AssignedJobFree(&queued->job);
        free(queued);
    }
    return NULL;
}

static void Enqueue(Worker *worker, const AssignedJob *job, unsigned linkId) {
    QueuedJob *queued = calloc(1, sizeof(*queued));
    if (queued == NULL) {
        LOG_WARN("out of memory, job %s dropped", job->jobId);
        AssignedJob copy = *job;
        AssignedJobFree(&copy);
        return;
    }
    queued->job = *job;
    queued->linkId = linkId;
    pthread_mutex_lock(&worker->mutex);
    if (worker->tail != NULL) worker->tail->next = queued;
    else worker->head = queued;
    worker->tail = queued;
    pthread_cond_signal(&worker->wake);
    pthread_mutex_unlock(&worker->mutex);
}

static void OnJobAssign(Worker *worker, unsigned linkId, const unsigned char *payload, size_t size) {
    char jobId[JOB_ID_BYTES], error[256];
    if (!AssignJobId(payload, size, jobId, sizeof(jobId))) jobId[0] = '\0';
    const char *pending = AssemblerJobId(&worker->assembler);
    if (pending != NULL && jobId[0] != '\0' && strcmp(pending, jobId) != 0) {
        LOG_WARN("dropping the incomplete job '%s' in favour of '%s'", pending, jobId);
        AssemblerReset(&worker->assembler);
    }
    AssignedJob job;
    switch (AssemblerAdd(&worker->assembler, payload, size, &job, error, sizeof(error))) {
        case ASSEMBLE_PENDING: break;
        case ASSEMBLE_COMPLETE: Enqueue(worker, &job, linkId); break;
        case ASSEMBLE_INVALID: {
            char message[320];
            snprintf(message, sizeof(message), "invalid job: %s", error);
            if (jobId[0] != '\0') ReplyError(worker, jobId, message);
            else LOG_WARN("%s", message);
            break;
        }
    }
}

static void NodeUp(Node *node, unsigned id, const char *hubNode, const char *session, void *user) {
    (void)node; (void)id; (void)user;
    LOG_INFO("connected to the hub '%s' (%s)", hubNode, session);
}

static void NodeDown(Node *node, unsigned id, const char *reason, void *user) {
    (void)node; (void)id;
    LOG_WARN("lost the hub: %s", reason);
    AssemblerReset(&((Worker *)user)->assembler);
}

static void NodeMessage(Node *node, unsigned id, int type, const unsigned char *payload, size_t size, void *user) {
    (void)node;
    if (type == MSG_JOB_ASSIGN) OnJobAssign(user, id, payload, size);
}

static void NodeError(Node *node, const char *text, void *user) {
    (void)node; (void)user;
    LOG_WARN("could not reach the hub: %s", text);
}

static void OnSignal(int signalNumber) {
    (void)signalNumber;
    atomic_store(&gWorker.stopping, true);
    if (gWorker.node != NULL) NodeStop(gWorker.node);
}

static void Usage(const char *program) {
    fprintf(stderr, "usage: %s --name NODE [--config FILE] [--max-grid-mib N] [--prefer-chacha20] [--verbose]\n", program);
}

int main(int argc, char **argv) {
    const char *configPath = "config.toml", *name = NULL;
    double maxGridMib = -1;
    bool preferChacha = false;
    static const struct option options[] = {{"config", 1, 0, 'c'}, {"name", 1, 0, 'n'}, {"max-grid-mib", 1, 0, 'g'}, {"prefer-chacha20", 0, 0, 'p'},
                                            {"verbose", 0, 0, 'v'}, {"debug-delay-s", 1, 0, 'd'}, {0, 0, 0, 0}};
    int option;
    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        switch (option) {
            case 'c': configPath = optarg; break;
            case 'n': name = optarg; break;
            case 'g': maxGridMib = atof(optarg); break;
            case 'p': preferChacha = true; break;
            case 'v': gLogVerbose = true; break;
            case 'd': gWorker.debugDelayS = atof(optarg); break;
            default: Usage(argv[0]); return 2;
        }
    }
    if (name == NULL) {
        Usage(argv[0]);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, OnSignal);
    signal(SIGINT, OnSignal);

    ClusterConfig config;
    char error[256];
    if (!ConfigLoad(configPath, &config, error, sizeof(error))) {
        fprintf(stderr, "astrea-worker: %s\n", error);
        return 2;
    }
    gWorker.maxGridBytes = maxGridMib >= 0 ? (uint64_t)(maxGridMib * MIB) : DefaultMaxGridBytes();
    AssemblerInit(&gWorker.assembler);
    pthread_mutex_init(&gWorker.mutex, NULL);
    pthread_cond_init(&gWorker.wake, NULL);
    NodeCallbacks callbacks = {NodeUp, NodeDown, NodeMessage, NULL, NodeError};
    gWorker.node = NodeCreate(&config, name, ROLE_WORKER, config.hubPort, preferChacha, callbacks, &gWorker, error, sizeof(error));
    if (gWorker.node == NULL) {
        fprintf(stderr, "astrea-worker: %s\n", error);
        return 1;
    }
    printf("worker '%s' dialing %s:%d (grid limit %.0f MiB)\n", name, config.hubAddress, config.hubPort, (double)gWorker.maxGridBytes / MIB);
    fflush(stdout);
    pthread_t jobThread;
    pthread_create(&jobThread, NULL, JobThread, &gWorker);
    NodeRun(gWorker.node);
    atomic_store(&gWorker.stopping, true);
    pthread_mutex_lock(&gWorker.mutex);
    pthread_cond_broadcast(&gWorker.wake);
    pthread_mutex_unlock(&gWorker.mutex);
    pthread_join(jobThread, NULL);
    AssemblerReset(&gWorker.assembler);
    NodeDestroy(gWorker.node);
    return 0;
}
