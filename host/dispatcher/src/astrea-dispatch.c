/* astrea-dispatch: the coordinator side of the distributed fusion.
 *
 *   astrea-dispatch --config config.toml --out DIR --min-workers N [--wait S] [--job-timeout S] [--prefer-chacha20] [--verbose]
 *                   <grid and fusion options> VIEW.avw...
 *
 * It listens as the hub, waits for the workers, hands them the views over the TLS 1.3 links in round robin and merges
 * what they return into one volume with the exact weighted average. The grid, the poses and the parameters are fixed
 * here, so every worker integrates into the same voxel grid.
 *
 * Each worker returns one partial volume as sparse blocks; blocks are folded into the accumulator only after every part
 * of a worker's result arrived, so a result that never completes can be discarded without leaving a trace. A worker
 * that disconnects, refuses the job, answers with bad statistics or does not finish in time is dropped for the rest of
 * the run and its views go to the workers that are left in a new round. The merge does not depend on which worker fused
 * which view, so the result is the same as if nothing had failed.
 *
 * The volume is written as raw float32 arrays plus volume.json (see fusion/src/view-io.c), and dispatch.json holds the
 * statistics of the run. */
#include <errno.h>
#include <getopt.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "astrea-config.h"
#include "astrea-link.h"
#include "astrea-log.h"
#include "fusion-cli.h"
#include "job-codec.h"

#define DEFAULT_JOB_TIMEOUT_S 900.0
#define DEFAULT_WAIT_S 120.0
#define POLL_PERIOD_MS 100
#define NODE_LIST_BYTES 512
#define REASON_TEXT_BYTES 640
#define MAX_FAILURES 64
#define MIB (1024.0 * 1024.0)

typedef struct {
    unsigned id;
    char node[NODE_NAME_BYTES];
    Role role;
    bool connected;
} PeerRecord;

typedef enum { JOB_RUNNING, JOB_OK, JOB_FAILED } JobState;

typedef struct {
    char jobId[JOB_ID_BYTES];
    char node[NODE_NAME_BYTES];
    unsigned peerId;
    size_t *positions;
    size_t count;
    double sentAt, deadline, finishedAt;
    size_t sentBytes, receivedBytes, blockCount;
    JobState state;
    char reason[REASON_TEXT_BYTES];
    ResultCollector collector;
} Job;

typedef struct {
    ClusterConfig config;
    Hub *hub;
    FusionCli cli;
    char **viewPaths;
    size_t viewCount;
    double jobTimeoutS;
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    PeerRecord peers[MAX_PEERS];
    Job *jobs;
    size_t jobCount;
} Dispatcher;

static Dispatcher gDispatcher;
static atomic_bool gInterrupted;

static double Now(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec * 1e-9;
}

static void Fail(const char *format, ...) __attribute__((format(printf, 1, 2), noreturn));

static void Fail(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    fprintf(stderr, "astrea-dispatch: ");
    vfprintf(stderr, format, arguments);
    fprintf(stderr, "\n");
    va_end(arguments);
    exit(2);
}

/* ----- hub callbacks, called from the thread of each link ----- */

static PeerRecord *FindPeer(Dispatcher *d, unsigned id) {
    for (int slot = 0; slot < MAX_PEERS; slot++)
        if (d->peers[slot].connected && d->peers[slot].id == id) return &d->peers[slot];
    return NULL;
}

static void OnPeerUp(Hub *hub, unsigned id, const char *node, Role role, const char *session, void *user) {
    (void)hub;
    Dispatcher *d = user;
    pthread_mutex_lock(&d->mutex);
    for (int slot = 0; slot < MAX_PEERS; slot++) {
        if (d->peers[slot].connected) continue;
        d->peers[slot].id = id;
        snprintf(d->peers[slot].node, sizeof(d->peers[slot].node), "%s", node);
        d->peers[slot].role = role;
        d->peers[slot].connected = true;
        break;
    }
    pthread_cond_broadcast(&d->changed);
    pthread_mutex_unlock(&d->mutex);
    LOG_INFO("%s (%s) connected over %s", node, RoleName(role), session);
}

static void FailJob(Job *job, const char *reason) {
    if (job->state != JOB_RUNNING) return;
    job->state = JOB_FAILED;
    job->finishedAt = Now();
    snprintf(job->reason, sizeof(job->reason), "%s", reason);
}

static void OnPeerDown(Hub *hub, unsigned id, const char *node, Role role, const char *reason, void *user) {
    (void)hub;
    Dispatcher *d = user;
    pthread_mutex_lock(&d->mutex);
    PeerRecord *peer = FindPeer(d, id);
    if (peer != NULL) peer->connected = false;
    for (size_t position = 0; position < d->jobCount; position++) {
        Job *job = &d->jobs[position];
        if (job->peerId != id || role != ROLE_WORKER) continue;
        char text[REASON_TEXT_BYTES];
        snprintf(text, sizeof(text), "%s disconnected during the job: %s", job->node, reason);
        FailJob(job, text);
    }
    pthread_cond_broadcast(&d->changed);
    pthread_mutex_unlock(&d->mutex);
    LOG_INFO("%s (%s) lost: %s", node, RoleName(role), reason);
}

static Job *FindJob(Dispatcher *d, const char *jobId) {
    for (size_t position = 0; position < d->jobCount; position++)
        if (strcmp(d->jobs[position].jobId, jobId) == 0) return &d->jobs[position];
    return NULL;
}

static void FinishCollectedJob(Job *job) {
    job->finishedAt = Now();
    ResultCollector *collector = &job->collector;
    char reason[REASON_TEXT_BYTES];
    if (!collector->ok) {
        snprintf(reason, sizeof(reason), "%s failed the job: %s", job->node, collector->error);
        FailJob(job, reason);
    } else if (collector->statCount != job->count) {
        snprintf(reason, sizeof(reason), "%s returned statistics for %zu of its %zu views", job->node, collector->statCount, job->count);
        FailJob(job, reason);
    } else {
        job->state = JOB_OK;
    }
}

static void OnMessage(Hub *hub, unsigned id, int type, const unsigned char *payload, size_t size, void *user) {
    Dispatcher *d = user;
    if (type != MSG_JOB_RESULT) return;
    char jobId[JOB_ID_BYTES], error[256] = "";
    bool closePeer = false;
    pthread_mutex_lock(&d->mutex);
    PeerRecord *peer = FindPeer(d, id);
    bool named = MpGetString(payload, size, "jobId", jobId, sizeof(jobId));
    Job *job = named ? FindJob(d, jobId) : NULL;
    if (job == NULL || peer == NULL || strcmp(job->node, peer->node) != 0) {
        LOG_WARN("ignoring a result for unknown job '%s' from %s", named ? jobId : "?", peer != NULL ? peer->node : "?");
    } else if (job->state == JOB_RUNNING) {
        AssembleStatus status = ResultCollectorAdd(&job->collector, payload, size, error, sizeof(error));
        if (status == ASSEMBLE_COMPLETE) FinishCollectedJob(job);
        else if (status == ASSEMBLE_INVALID) {
            char reason[REASON_TEXT_BYTES];
            snprintf(reason, sizeof(reason), "%s sent an invalid result: %s", job->node, error);
            FailJob(job, reason);
            closePeer = true;
        }
    }
    pthread_cond_broadcast(&d->changed);
    pthread_mutex_unlock(&d->mutex);
    if (closePeer) HubClosePeer(hub, id, "protocol error in a job result");
}

static void OnReject(Hub *hub, const char *reason, void *user) {
    (void)hub; (void)user;
    LOG_WARN("rejected connection: %s", reason);
}

/* ----- workers ----- */

/* Names of the connected workers, sorted, in `names`; returns how many. */
static size_t ConnectedWorkers(Dispatcher *d, char names[][NODE_NAME_BYTES], unsigned *ids) {
    size_t count = 0;
    for (int slot = 0; slot < MAX_PEERS; slot++) {
        PeerRecord *peer = &d->peers[slot];
        if (!peer->connected || peer->role != ROLE_WORKER) continue;
        size_t at = count++;
        while (at > 0 && strcmp(names[at - 1], peer->node) > 0) {
            strcpy(names[at], names[at - 1]);
            if (ids != NULL) ids[at] = ids[at - 1];
            at--;
        }
        snprintf(names[at], NODE_NAME_BYTES, "%s", peer->node);
        if (ids != NULL) ids[at] = peer->id;
    }
    return count;
}

static void JoinNames(char names[][NODE_NAME_BYTES], size_t count, char *out, size_t capacity) {
    out[0] = '\0';
    for (size_t position = 0; position < count; position++) {
        size_t used = strlen(out);
        snprintf(out + used, capacity - used, "%s%s", position > 0 ? ", " : "", names[position]);
    }
}

static void WaitForWorkers(Dispatcher *d, size_t minimum, double timeoutS, char workers[][NODE_NAME_BYTES], size_t *count) {
    double deadline = Now() + timeoutS;
    pthread_mutex_lock(&d->mutex);
    while ((*count = ConnectedWorkers(d, workers, NULL)) < minimum) {
        if (atomic_load(&gInterrupted)) exit(130);
        if (Now() > deadline) {
            char list[NODE_LIST_BYTES];
            JoinNames(workers, *count, list, sizeof(list));
            pthread_mutex_unlock(&d->mutex);
            Fail("%zu of %zu workers connected after %.0f s: [%s]", *count, minimum, timeoutS, list);
        }
        struct timespec wake;
        clock_gettime(CLOCK_REALTIME, &wake);
        wake.tv_nsec += POLL_PERIOD_MS * 1000000L;
        wake.tv_sec += wake.tv_nsec / 1000000000L;
        wake.tv_nsec %= 1000000000L;
        pthread_cond_timedwait(&d->changed, &d->mutex, &wake);
    }
    pthread_mutex_unlock(&d->mutex);
}

/* ----- rounds ----- */

typedef struct {
    Dispatcher *dispatcher;
    unsigned peerId;
} SendTarget;

static bool SendToWorker(const unsigned char *payload, size_t size, void *user) {
    SendTarget *target = user;
    return HubSend(target->dispatcher->hub, target->peerId, MSG_JOB_ASSIGN, payload, size);
}

static bool LoadViews(Dispatcher *d, const Job *job, View **views, char *error, size_t errorCapacity) {
    *views = calloc(job->count > 0 ? job->count : 1, sizeof(View));
    if (*views == NULL) return false;
    for (size_t position = 0; position < job->count; position++) {
        if (!ViewRead(d->viewPaths[job->positions[position]], &(*views)[position], error, errorCapacity)) {
            for (size_t done = 0; done < position; done++) ViewFree(&(*views)[done]);
            free(*views);
            *views = NULL;
            return false;
        }
    }
    return true;
}

static void SendJob(Dispatcher *d, Job *job) {
    View *views;
    char error[REASON_TEXT_BYTES] = "";
    if (!LoadViews(d, job, &views, error, sizeof(error))) Fail("%s", error[0] != '\0' ? error : "out of memory");
    const View **pointers = calloc(job->count > 0 ? job->count : 1, sizeof(View *));
    for (size_t position = 0; position < job->count; position++) pointers[position] = &views[position];
    SendTarget target = {d, job->peerId};
    bool sent = SendAssignParts(job->jobId, &d->cli.grid, &d->cli.params, &d->cli.settings, pointers, job->count, SendToWorker, &target, &job->sentBytes, error, sizeof(error));
    for (size_t position = 0; position < job->count; position++) ViewFree(&views[position]);
    free(views);
    free(pointers);
    pthread_mutex_lock(&d->mutex);
    job->sentAt = Now();
    job->deadline = job->sentAt + d->jobTimeoutS;
    if (!sent) {
        char reason[REASON_TEXT_BYTES];
        snprintf(reason, sizeof(reason), "%s (worker) is not connected", job->node);
        FailJob(job, reason);
    }
    pthread_mutex_unlock(&d->mutex);
}

static bool AnyRunning(Dispatcher *d) {
    for (size_t position = 0; position < d->jobCount; position++)
        if (d->jobs[position].state == JOB_RUNNING) return true;
    return false;
}

/* Marks the jobs past their deadline as failed; returns the earliest deadline still running. */
static double ExpireJobs(Dispatcher *d, double now) {
    double earliest = now + 1.0;
    for (size_t position = 0; position < d->jobCount; position++) {
        Job *job = &d->jobs[position];
        if (job->state != JOB_RUNNING) continue;
        if (now >= job->deadline) {
            char reason[REASON_TEXT_BYTES];
            snprintf(reason, sizeof(reason), "%s did not finish within %.0f s", job->node, d->jobTimeoutS);
            FailJob(job, reason);
        } else if (job->deadline < earliest) {
            earliest = job->deadline;
        }
    }
    return earliest;
}

static void WaitForRound(Dispatcher *d) {
    pthread_mutex_lock(&d->mutex);
    while (AnyRunning(d)) {
        if (atomic_load(&gInterrupted)) exit(130);
        double earliest = ExpireJobs(d, Now());
        if (!AnyRunning(d)) break;
        double wait = earliest - Now();
        if (wait > 0.5) wait = 0.5;
        struct timespec wake;
        clock_gettime(CLOCK_REALTIME, &wake);
        long nanos = (long)(wait * 1e9) + wake.tv_nsec;
        wake.tv_sec += nanos / 1000000000L;
        wake.tv_nsec = nanos % 1000000000L;
        pthread_cond_timedwait(&d->changed, &d->mutex, &wake);
    }
    pthread_mutex_unlock(&d->mutex);
}

typedef struct {
    Job *items;
    size_t count, capacity;
} JobList;

typedef struct {
    char node[NODE_NAME_BYTES];
    char reason[REASON_TEXT_BYTES];
} Failure;

static void BuildRoundJobs(Dispatcher *d, const char *scanId, int attempt, const size_t *remaining, size_t remainingCount, char candidates[][NODE_NAME_BYTES], const unsigned *peerIds,
                           size_t candidateCount, Job *jobs, size_t *jobCount) {
    *jobCount = 0;
    for (size_t share = 0; share < candidateCount; share++) {
        size_t count = remainingCount > share ? (remainingCount - share + candidateCount - 1) / candidateCount : 0;
        if (count == 0) continue;
        Job *job = &jobs[(*jobCount)++];
        memset(job, 0, sizeof(*job));
        snprintf(job->jobId, sizeof(job->jobId), "%s-%d-%s", scanId, attempt, candidates[share]);
        snprintf(job->node, sizeof(job->node), "%s", candidates[share]);
        job->peerId = peerIds[share];
        job->positions = calloc(count, sizeof(size_t));
        job->count = count;
        for (size_t item = 0; item < count; item++) job->positions[item] = remaining[share + item * candidateCount];
        ResultCollectorInit(&job->collector);
    }
    (void)d;
}

typedef struct {
    Job *kept;
    size_t count, capacity;
} CompletedJobs;

static void RememberCompleted(CompletedJobs *completed, const Job *job) {
    if (completed->count == completed->capacity) {
        completed->capacity = completed->capacity ? completed->capacity * 2 : 8;
        completed->kept = realloc(completed->kept, completed->capacity * sizeof(Job));
        if (completed->kept == NULL) Fail("out of memory");
    }
    completed->kept[completed->count++] = *job;
}

static void RunRound(Dispatcher *d, Job *jobs, size_t jobCount, CompletedJobs *completed, Failure *failures, size_t *failureCount, char failedNodes[][NODE_NAME_BYTES], size_t *failedCount,
                     size_t *lost, size_t *lostCount) {
    pthread_mutex_lock(&d->mutex);
    d->jobs = jobs;
    d->jobCount = jobCount;
    pthread_mutex_unlock(&d->mutex);
    for (size_t position = 0; position < jobCount; position++) SendJob(d, &jobs[position]);
    WaitForRound(d);
    pthread_mutex_lock(&d->mutex);
    d->jobs = NULL;
    d->jobCount = 0;
    pthread_mutex_unlock(&d->mutex);
    *lostCount = 0;
    for (size_t position = 0; position < jobCount; position++) {
        Job *job = &jobs[position];
        if (job->state == JOB_OK) {
            RememberCompleted(completed, job);
            continue;
        }
        LOG_WARN("%s failed (%s); its %zu views go to the other workers", job->node, job->reason, job->count);
        snprintf(failedNodes[(*failedCount)++], NODE_NAME_BYTES, "%s", job->node);
        if (*failureCount < MAX_FAILURES) {
            snprintf(failures[*failureCount].node, NODE_NAME_BYTES, "%s", job->node);
            snprintf(failures[*failureCount].reason, REASON_TEXT_BYTES, "%s", job->reason);
            (*failureCount)++;
        }
        for (size_t item = 0; item < job->count; item++) lost[(*lostCount)++] = job->positions[item];
        free(job->positions);
        ResultCollectorFree(&job->collector);
    }
}

static int ComparePositions(const void *a, const void *b) {
    size_t x = *(const size_t *)a, y = *(const size_t *)b;
    return x < y ? -1 : (x > y);
}

static bool IsFailed(char failedNodes[][NODE_NAME_BYTES], size_t failedCount, const char *node) {
    for (size_t position = 0; position < failedCount; position++)
        if (strcmp(failedNodes[position], node) == 0) return true;
    return false;
}

/* ----- output ----- */

static void WriteJsonString(FILE *file, const char *text) {
    fputc('"', file);
    for (const unsigned char *c = (const unsigned char *)text; *c != '\0'; c++) {
        if (*c == '"' || *c == '\\') fprintf(file, "\\%c", *c);
        else if (*c < 0x20) fprintf(file, "\\u%04x", *c);
        else fputc(*c, file);
    }
    fputc('"', file);
}

static bool WriteStatistics(const char *directory, const CompletedJobs *completed, const Failure *failures, size_t failureCount, const double *keptPercent, size_t viewCount, double wallSeconds,
                            double mergeSeconds) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/dispatch.json", directory);
    FILE *file = fopen(path, "w");
    if (file == NULL) return false;
    fprintf(file, "{\"wallSeconds\": %.6f, \"mergeSeconds\": %.6f, \"workers\": [", wallSeconds, mergeSeconds);
    for (size_t position = 0; position < completed->count; position++) {
        const Job *job = &completed->kept[position];
        fprintf(file, "%s{\"node\": ", position > 0 ? ", " : "");
        WriteJsonString(file, job->node);
        fprintf(file, ", \"views\": %zu, \"fusionSeconds\": %.6f, \"roundTripSeconds\": %.6f, \"blocks\": %zu, \"sentBytes\": %zu, \"receivedBytes\": %zu, \"positions\": [", job->count,
                job->collector.elapsedS, job->finishedAt - job->sentAt, job->blockCount, job->sentBytes, job->receivedBytes);
        for (size_t item = 0; item < job->count; item++) fprintf(file, "%s%zu", item > 0 ? ", " : "", job->positions[item]);
        fprintf(file, "]}");
    }
    fprintf(file, "], \"failures\": [");
    for (size_t position = 0; position < failureCount; position++) {
        char text[NODE_NAME_BYTES + REASON_TEXT_BYTES + 4];
        snprintf(text, sizeof(text), "%s: %s", failures[position].node, failures[position].reason);
        fprintf(file, "%s", position > 0 ? ", " : "");
        WriteJsonString(file, text);
    }
    fprintf(file, "], \"keptPercent\": [");
    for (size_t position = 0; position < viewCount; position++) fprintf(file, "%s%.17g", position > 0 ? ", " : "", keptPercent[position]);
    fprintf(file, "]}\n");
    return fclose(file) == 0;
}

/* ----- the run ----- */

static void MergeOutcomes(Dispatcher *d, CompletedJobs *completed, Volume *volume, double *keptPercent, uint32_t *viewIndices) {
    for (size_t position = 0; position < completed->count; position++) {
        Job *job = &completed->kept[position];
        char error[256] = "";
        if (!ResultMergeInto(&job->collector, volume, &job->blockCount, &job->receivedBytes, error, sizeof(error))) Fail("%s returned an invalid result: %s", job->node, error[0] != '\0' ? error : "malformed blocks");
        for (size_t item = 0; item < job->count; item++) {
            keptPercent[job->positions[item]] = job->collector.keptPercent[item];
            viewIndices[job->positions[item]] = job->collector.viewIndices[item];
        }
    }
    (void)d;
}

static void FuseOnWorkers(Dispatcher *d, char workers[][NODE_NAME_BYTES], size_t workerCount, const char *outDirectory) {
    double started = Now();
    char scanId[9];
    snprintf(scanId, sizeof(scanId), "%08x", (unsigned)(started * 1000) ^ (unsigned)getpid());
    size_t *remaining = calloc(d->viewCount, sizeof(size_t));
    size_t *lost = calloc(d->viewCount, sizeof(size_t));
    size_t remainingCount = d->viewCount, lostCount = 0;
    for (size_t position = 0; position < d->viewCount; position++) remaining[position] = position;
    CompletedJobs completed = {0};
    Failure *failures = calloc(MAX_FAILURES, sizeof(Failure));
    size_t failureCount = 0, failedCount = 0;
    char (*failedNodes)[NODE_NAME_BYTES] = calloc(MAX_PEERS * 8, NODE_NAME_BYTES);
    int attempt = 0;
    while (remainingCount > 0) {
        char (*connected)[NODE_NAME_BYTES] = calloc(MAX_PEERS, NODE_NAME_BYTES), (*candidates)[NODE_NAME_BYTES] = calloc(MAX_PEERS, NODE_NAME_BYTES);
        unsigned connectedIds[MAX_PEERS], candidateIds[MAX_PEERS];
        pthread_mutex_lock(&d->mutex);
        size_t connectedCount = ConnectedWorkers(d, connected, connectedIds), candidateCount = 0;
        pthread_mutex_unlock(&d->mutex);
        for (size_t position = 0; position < workerCount; position++) {
            bool found = false;
            unsigned newest = 0;
            for (size_t other = 0; other < connectedCount && !IsFailed(failedNodes, failedCount, workers[position]); other++) {
                if (strcmp(workers[position], connected[other]) != 0) continue;
                found = true;
                if (connectedIds[other] > newest) newest = connectedIds[other];
            }
            if (!found) continue;
            snprintf(candidates[candidateCount], NODE_NAME_BYTES, "%s", workers[position]);
            candidateIds[candidateCount++] = newest;
        }
        if (candidateCount == 0) {
            char reasons[2048] = "";
            for (size_t position = 0; position < failureCount; position++) {
                size_t used = strlen(reasons);
                snprintf(reasons + used, sizeof(reasons) - used, "%s%s: %s", position > 0 ? "; " : "", failures[position].node, failures[position].reason);
            }
            Fail("no workers left to fuse %zu of %zu views (%s)", remainingCount, d->viewCount, reasons[0] != '\0' ? reasons : "none of them is connected");
        }
        Job *jobs = calloc(candidateCount, sizeof(Job));
        size_t jobCount;
        BuildRoundJobs(d, scanId, attempt++, remaining, remainingCount, candidates, candidateIds, candidateCount, jobs, &jobCount);
        RunRound(d, jobs, jobCount, &completed, failures, &failureCount, failedNodes, &failedCount, lost, &lostCount);
        free(jobs);
        free(connected);
        free(candidates);
        qsort(lost, lostCount, sizeof(size_t), ComparePositions);
        memcpy(remaining, lost, lostCount * sizeof(size_t));
        remainingCount = lostCount;
    }
    double mergeStarted = Now();
    Volume volume;
    if (!VolumeInit(&volume, &d->cli.grid, d->cli.settings.truncationMm)) Fail("cannot allocate a volume of %llu bytes", (unsigned long long)GridMemoryBytes(&d->cli.grid));
    double *keptPercent = calloc(d->viewCount, sizeof(double));
    uint32_t *viewIndices = calloc(d->viewCount, sizeof(uint32_t));
    MergeOutcomes(d, &completed, &volume, keptPercent, viewIndices);
    double mergeSeconds = Now() - mergeStarted, wallSeconds = Now() - started;
    char error[256] = "";
    if (!VolumeWriteRaw(&volume, outDirectory, viewIndices, keptPercent, d->viewCount, wallSeconds, error, sizeof(error)) ||
        !WriteStatistics(outDirectory, &completed, failures, failureCount, keptPercent, d->viewCount, wallSeconds, mergeSeconds)) {
        Fail("%s", error[0] != '\0' ? error : "cannot write the statistics");
    }
    for (size_t position = 0; position < completed.count; position++) {
        free(completed.kept[position].positions);
        ResultCollectorFree(&completed.kept[position].collector);
    }
    free(completed.kept);
    VolumeFree(&volume);
    free(keptPercent);
    free(viewIndices);
    free(remaining);
    free(lost);
    free(failures);
    free(failedNodes);
}

static void *ServeThread(void *argument) {
    HubServe(argument);
    return NULL;
}

static void OnSignal(int signalNumber) {
    (void)signalNumber;
    atomic_store(&gInterrupted, true);
}

static void Usage(const char *program) {
    fprintf(stderr, "usage: %s --out DIR [--config FILE] [--min-workers N] [--wait S] [--job-timeout S] [--prefer-chacha20] [--verbose]\n       %s VIEW.avw...\n", program, FUSION_USAGE);
}

int main(int argc, char **argv) {
    enum { OPT_CONFIG = 'c', OPT_OUT = 'o', OPT_MIN_WORKERS = 'm', OPT_WAIT = 'w', OPT_TIMEOUT = 't', OPT_CHACHA = 'p', OPT_VERBOSE = 'v' };
    static const struct option options[] = {{"config", 1, 0, OPT_CONFIG}, {"out", 1, 0, OPT_OUT}, {"min-workers", 1, 0, OPT_MIN_WORKERS}, {"wait", 1, 0, OPT_WAIT},
                                            {"job-timeout", 1, 0, OPT_TIMEOUT}, {"prefer-chacha20", 0, 0, OPT_CHACHA}, {"verbose", 0, 0, OPT_VERBOSE}, FUSION_LONG_OPTIONS, {0, 0, 0, 0}};
    Dispatcher *d = &gDispatcher;
    const char *configPath = "config.toml", *outDirectory = NULL;
    size_t minWorkers = 1;
    double waitS = DEFAULT_WAIT_S;
    bool preferChacha = false;
    d->jobTimeoutS = DEFAULT_JOB_TIMEOUT_S;
    FusionCliInit(&d->cli);
    int option;
    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        switch (option) {
            case OPT_CONFIG: configPath = optarg; break;
            case OPT_OUT: outDirectory = optarg; break;
            case OPT_MIN_WORKERS: minWorkers = (size_t)atoi(optarg); break;
            case OPT_WAIT: waitS = atof(optarg); break;
            case OPT_TIMEOUT: d->jobTimeoutS = atof(optarg); break;
            case OPT_CHACHA: preferChacha = true; break;
            case OPT_VERBOSE: gLogVerbose = true; break;
            default:
                if (!FusionCliHandle(&d->cli, option, optarg)) {
                    Usage(argv[0]);
                    return 2;
                }
        }
    }
    d->viewPaths = argv + optind;
    d->viewCount = (size_t)(argc - optind);
    if (outDirectory == NULL || !FusionCliComplete(&d->cli) || d->viewCount < 1) {
        Usage(argv[0]);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, OnSignal);
    signal(SIGTERM, OnSignal);
    char error[256];
    if (!ConfigLoad(configPath, &d->config, error, sizeof(error))) Fail("%s", error);
    pthread_mutex_init(&d->mutex, NULL);
    pthread_cond_init(&d->changed, NULL);
    HubCallbacks callbacks = {OnPeerUp, OnPeerDown, OnMessage, NULL, OnReject};
    d->hub = HubCreate(&d->config, d->config.hubPort, preferChacha, callbacks, d, error, sizeof(error));
    if (d->hub == NULL || !HubListen(d->hub, error, sizeof(error))) Fail("%s", error);
    pthread_t serveThread;
    pthread_create(&serveThread, NULL, ServeThread, d->hub);
    printf("hub listening on %s:%d; waiting for %zu worker(s)...\n", d->config.hubBindAddress, d->config.hubPort, minWorkers);
    fflush(stdout);

    char (*workers)[NODE_NAME_BYTES] = calloc(MAX_PEERS, NODE_NAME_BYTES);
    size_t workerCount;
    WaitForWorkers(d, minWorkers, waitS, workers, &workerCount);
    char list[NODE_LIST_BYTES];
    JoinNames(workers, workerCount, list, sizeof(list));
    printf("fusing on %s\n", list);
    fflush(stdout);
    FuseOnWorkers(d, workers, workerCount, outDirectory);

    HubStop(d->hub);
    pthread_join(serveThread, NULL);
    HubDestroy(d->hub);
    free(workers);
    return 0;
}
