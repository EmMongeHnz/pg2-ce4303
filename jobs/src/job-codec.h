/* Conversion between the `JOB_ASSIGN` / `JOB_RESULT` messages and the objects of the fusion library, for both ends.
 *
 * A job travels as several parts of about 1 MiB. The worker side decodes each part as it arrives (decompressing the
 * views), checks that every part agrees on the grid and the parameters and hands the job over once every part is there,
 * in any order; it answers with blocks compressed with zstd and grouped into parts of about 1 MiB. The coordinator side
 * does the opposite: it cuts a job into parts, collects the parts of a result in any order and folds the blocks into
 * a volume once every part has arrived. */
#ifndef ASTREA_JOB_CODEC_H
#define ASTREA_JOB_CODEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "astrea-msgpack.h"
#include "fusion.h"

#define JOB_ID_BYTES 96
#define MAX_JOB_PARTS 4096
#define MAX_PART_BYTES (1024 * 1024)
#define ZSTD_LEVEL 3

typedef bool (*PartSender)(const unsigned char *payload, size_t size, void *user);

typedef struct {
    char jobId[JOB_ID_BYTES];
    GridSpec grid;
    PreprocessParams params;
    FusionSettings fusion;
    View *views;
    size_t viewCount;
} AssignedJob;

void AssignedJobFree(AssignedJob *job);

typedef struct {
    char jobId[JOB_ID_BYTES];
    int64_t parts;
    int64_t received;
    bool *seen;
    AssignedJob header;
    View **partViews;
    size_t *partViewCounts;
    bool active;
} AssignAssembler;

void AssemblerInit(AssignAssembler *assembler);
void AssemblerReset(AssignAssembler *assembler);
const char *AssemblerJobId(const AssignAssembler *assembler);

typedef enum { ASSEMBLE_PENDING, ASSEMBLE_COMPLETE, ASSEMBLE_INVALID } AssembleStatus;

/* Adds one JOB_ASSIGN payload. On ASSEMBLE_COMPLETE `job` owns the views and the assembler is reset; on
 * ASSEMBLE_INVALID `error` says why and the assembler is reset. */
AssembleStatus AssemblerAdd(AssignAssembler *assembler, const unsigned char *payload, size_t size, AssignedJob *job, char *error, size_t errorCapacity);

/* Job id of a JOB_ASSIGN payload, so a message that cannot be decoded can still be answered. */
bool AssignJobId(const unsigned char *payload, size_t size, char *out, size_t capacity);

typedef struct {
    MpWriter encoded;
    size_t blockCount;
    size_t payloadBytes;
} EncodedBlock;

/* The compressed blocks of a volume, ready to be grouped into the parts of a result. */
typedef struct {
    EncodedBlock *items;
    size_t count;
    size_t capacity;
    bool failed;
} EncodedBlockList;

void EncodedBlocksInit(EncodedBlockList *list);
void EncodedBlocksFree(EncodedBlockList *list);
bool EncodedBlocksAdd(EncodedBlockList *list, const VolumeBlock *block);

/* Sends the result of a job: the blocks grouped by size, then the statistics in part 0. */
bool SendResultParts(const char *jobId, double elapsedS, const uint32_t *viewIndices, const double *keptPercent, size_t viewCount, const EncodedBlockList *blocks, PartSender send, void *user);
bool SendErrorResult(const char *jobId, const char *message, PartSender send, void *user);

/* ----- coordinator side ----- */

/* Encodes the views and sends the JOB_ASSIGN parts of one job through `send`; `sentBytes` receives the compressed size of
 * the views. */
bool SendAssignParts(const char *jobId, const GridSpec *grid, const PreprocessParams *params, const FusionSettings *fusion, const View *const *views, size_t viewCount,
                     PartSender send, void *user, size_t *sentBytes, char *error, size_t errorCapacity);

/* Collects the JOB_RESULT parts of one job. The statistics of part 0 are read as soon as it arrives; the blocks stay
 * encoded until `ResultMergeInto`, so a result that never completes leaves no trace in the merged volume. */
typedef struct {
    char jobId[JOB_ID_BYTES];
    int64_t parts;
    int64_t received;
    unsigned char **payloads;
    size_t *sizes;
    bool started;
    bool haveFirst;
    bool ok;
    char error[256];
    double elapsedS;
    uint32_t *viewIndices;
    double *keptPercent;
    size_t statCount;
} ResultCollector;

void ResultCollectorInit(ResultCollector *collector);
void ResultCollectorFree(ResultCollector *collector);

/* ASSEMBLE_COMPLETE when every part is in; ASSEMBLE_INVALID (with `error`) when a part breaks the rules. */
AssembleStatus ResultCollectorAdd(ResultCollector *collector, const unsigned char *payload, size_t size, char *error, size_t errorCapacity);

/* Folds every block of a complete result into `volume` with the exact weighted average. */
bool ResultMergeInto(const ResultCollector *collector, Volume *volume, size_t *blockCount, size_t *receivedBytes, char *error, size_t errorCapacity);

#endif
