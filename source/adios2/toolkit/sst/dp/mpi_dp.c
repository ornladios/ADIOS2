/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * ADIOS is freely available under the terms of the BSD license described
 * in the COPYING file in the top level directory of this source distribution.
 *
 * mpi_dp.c
 *
 * Message Passing Interface (MPI) Data plane transport for ADIOS2 SST
 *
 * Data scheme of the main data structures introduced here:
 *
 * +-------------+     +-------------------+ +----------------+
 * | MpiStreamWR |     | MpiStreamWPR      | | MpiStreamRD    |
 * | (Writer)    |     | (WriterPerReader) | | (Reader)       |
 * |             |     |                   | |                |
 * | + Readers +------>| + ReaderCohort    | | + WriterCohort |
 * |   (DLIST)   |     |   (Array)         | |   (Array)      |
 * | + TimeSteps |     | + InterComm       | | + InterComm    |
 * |   (SLIST)   |     |                   | |                |
 * +-------------+     +-------------------+ +----------------+
 *
 *  - DLIST, doubly linked list, useful for O(1) removal.
 *  - SLIST, single linked list, useful for O(1) append, head, tail.
 *
 * Each reader cohort and writer cohort share one intercommunicator, created
 * collectively at open: writer rank 0 opens a port, the reader ranks connect
 * in ProvideWriterDataToReader and the writer ranks accept in
 * ConnectWriterPerReader.  Reader rank r and writer rank w address each other
 * by those ranks in the intercommunicator.
 */

#include "dp_interface.h"
#include "sst_data.h"
#include <adios2-perfstubs-interface.h>

#include <mpi.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>
#include <sys/queue.h>
#include <unistd.h>

#define MPI_DP_CONTACT_STRING_LEN 64
#define MPI_DP_COHORT_COMM_TAG 0x5354
#define QUOTE(name) #name
#define MACRO_TO_STR(name) QUOTE(name)

/*****Stream Basic Structures ***********************************************/

typedef struct _MpiReaderContactInfo
{
    char ContactString[MPI_DP_CONTACT_STRING_LEN];
    void *StreamRS;
    long taskID;
} *MpiReaderContactInfo;

typedef struct _MpiWriterContactInfo
{
    char ContactString[MPI_DP_CONTACT_STRING_LEN];
    void *StreamWPR;
    long taskID;
    char *PortName;
} *MpiWriterContactInfo;

/* Base Stream class, used implicitly */
typedef struct _MpiStream
{
    void *CP_Stream;
    int Rank;
    long taskID;
    MPI_Comm CohortComm;
} MpiStream;

/* Link Stream class, used implicitly */
typedef struct _MpiStreamLink
{
    int CohortSize;
    CP_PeerCohort PeerCohort;
    SstStats Stats;
} MpiStreamLink;

/**
 * Readers Stream.
 *
 * It contains the needed data to communicate with a single Writer.
 */
typedef struct _MpiStreamRD
{
    MpiStream Stream;
    MpiStreamLink Link;

    CMFormat ReadRequestFormat;
    struct _MpiReaderContactInfo MyContactInfo;
    struct _MpiWriterContactInfo *CohortWriterInfo;
    MPI_Comm InterComm;
} *MpiStreamRD;

/**
 * Writers Stream.
 *
 * It does not directly contains data related to each of the connected Readers.
 * Instead it contains a collection of MpiStreamWPR that represent the Stream
 * used for interacting with each (one/multiple) of the Readers.
 */
typedef struct _MpiStreamWR
{
    MpiStream Stream;

    CMFormat ReadReplyFormat;
    STAILQ_HEAD(TimeStepsListHead, _TimeStepsEntry) TimeSteps;
    TAILQ_HEAD(ReadersListHead, _MpiStreamWPR) Readers;
    pthread_rwlock_t LockTS;
    pthread_mutex_t MutexReaders;
} *MpiStreamWR;

/**
 * WritersPerReader streams.
 *
 * It is used in the Writer side to represent the Stream used for communicated
 * with a single Reader.
 */
typedef struct _MpiStreamWPR
{
    MpiStreamLink Link;
    struct _MpiStreamWR *StreamWR;

    struct _MpiWriterContactInfo MyContactInfo;
    struct _MpiReaderContactInfo *CohortReaderInfo;
    MPI_Comm InterComm;
    char MpiPortName[MPI_MAX_PORT_NAME];

    TAILQ_ENTRY(_MpiStreamWPR) entries;
} *MpiStreamWPR;

typedef struct _TimeStepsEntry
{
    size_t TimeStep;
    struct _SstData *Data;
    STAILQ_ENTRY(_TimeStepsEntry) entries;
} *TimeStepsEntry;

/*****Message Data Structures ***********************************************/

/**
 * Represents where the connection of two streams takes places:
 * Remotly|Locally.
 */
enum MPI_DP_COMM_TYPE
{
    MPI_DP_REMOTE = 0,
    MPI_DP_LOCAL = 1,
    MPI_DP_UNREACHABLE = 2,
};

typedef struct _MpiReadRequestMsg
{
    int NotifyCondition;
    int RequestingRank;
    size_t TimeStep;
    size_t Length;
    size_t Offset;
    void *StreamRS;
    void *StreamWPR;
} *MpiReadRequestMsg;

typedef struct _MpiReadReplyMsg
{
    char *Data;
    int NotifyCondition;
    size_t TimeStep;
    size_t DataLength;
    void *StreamRS;
} *MpiReadReplyMsg;

typedef struct _MpiCompletionHandle
{
    struct _MpiReadRequestMsg ReadRequest;

    CManager cm;
    void *CPStream;
    void *Buffer;
    int DestinationRank;
    enum MPI_DP_COMM_TYPE CommType;
} *MpiCompletionHandle;

static FMField MpiReadRequestList[] = {
    {"TimeStep", "integer", sizeof(size_t), FMOffset(MpiReadRequestMsg, TimeStep)},
    {"Offset", "integer", sizeof(size_t), FMOffset(MpiReadRequestMsg, Offset)},
    {"Length", "integer", sizeof(size_t), FMOffset(MpiReadRequestMsg, Length)},
    {"StreamWPR", "integer", sizeof(void *), FMOffset(MpiReadRequestMsg, StreamWPR)},
    {"StreamRS", "integer", sizeof(void *), FMOffset(MpiReadRequestMsg, StreamRS)},
    {"RequestingRank", "integer", sizeof(int), FMOffset(MpiReadRequestMsg, RequestingRank)},
    {"NotifyCondition", "integer", sizeof(int), FMOffset(MpiReadRequestMsg, NotifyCondition)},
    {NULL, NULL, 0, 0}};

static FMStructDescRec MpiReadRequestStructs[] = {
    {"MpiReadRequest", MpiReadRequestList, sizeof(struct _MpiReadRequestMsg), NULL},
    {NULL, NULL, 0, NULL}};

static FMField MpiReadReplyList[] = {
    {"TimeStep", "integer", sizeof(size_t), FMOffset(MpiReadReplyMsg, TimeStep)},
    {"StreamRS", "integer", sizeof(void *), FMOffset(MpiReadReplyMsg, StreamRS)},
    {"DataLength", "integer", sizeof(size_t), FMOffset(MpiReadReplyMsg, DataLength)},
    {"NotifyCondition", "integer", sizeof(int), FMOffset(MpiReadReplyMsg, NotifyCondition)},
    {"Data", "char[DataLength]", sizeof(char), FMOffset(MpiReadReplyMsg, Data)},
    {NULL, NULL, 0, 0}};

static FMStructDescRec MpiReadReplyStructs[] = {
    {"MpiReadReply", MpiReadReplyList, sizeof(struct _MpiReadReplyMsg), NULL},
    {NULL, NULL, 0, NULL}};

static FMField MpiReaderContactList[] = {
    {"ContactString", "char[" MACRO_TO_STR(MPI_DP_CONTACT_STRING_LEN) "]", sizeof(char),
     FMOffset(MpiReaderContactInfo, ContactString)},
    {"reader_ID", "integer", sizeof(void *), FMOffset(MpiReaderContactInfo, StreamRS)},
    {"taskID", "integer", sizeof(long), FMOffset(MpiReaderContactInfo, taskID)},
    {NULL, NULL, 0, 0}};

static FMStructDescRec MpiReaderContactStructs[] = {
    {"MpiReaderContactInfo", MpiReaderContactList, sizeof(struct _MpiReaderContactInfo), NULL},
    {NULL, NULL, 0, NULL}};

static FMField MpiWriterContactList[] = {
    {"ContactString", "char[" MACRO_TO_STR(MPI_DP_CONTACT_STRING_LEN) "]", sizeof(char),
     FMOffset(MpiWriterContactInfo, ContactString)},
    {"writer_ID", "integer", sizeof(void *), FMOffset(MpiWriterContactInfo, StreamWPR)},
    {"taskID", "integer", sizeof(long), FMOffset(MpiWriterContactInfo, taskID)},
    {"PortName", "string", sizeof(char *), FMOffset(MpiWriterContactInfo, PortName)},
    {NULL, NULL, 0, 0}};

static FMStructDescRec MpiWriterContactStructs[] = {
    {"MpiWriterContactInfo", MpiWriterContactList, sizeof(struct _MpiWriterContactInfo), NULL},
    {NULL, NULL, 0, NULL}};

/*****Internal functions*****************************************************/

/**
 * Return an unique process ID (Task ID) for the current process. We do this by
 * combining the PID of the process and the hostid (as return the same output
 * as `hostid` or the content of /etc/machine-id in modern UNIX-like systems).
 */
static uint64_t GetUniqueTaskId()
{
    return ((uint32_t)getpid() * (1ll << 32ll)) | (uint32_t)gethostid();
}

/**
 * Return an MPI communicator with the same members and rank order as the SST
 * cohort communicator.  The SST communicator is an ADIOS helper::Comm that does
 * not expose its MPI handle to C, so build one from MPI_COMM_WORLD.  Collective
 * over the cohort.
 */
static MPI_Comm MpiCohortComm(SMPI_Comm comm)
{
    int Size, WorldRank;
    MPI_Group WorldGroup, CohortGroup;
    MPI_Comm CohortComm;

    SMPI_Comm_size(comm, &Size);
    MPI_Comm_rank(MPI_COMM_WORLD, &WorldRank);
    int *WorldRanks = malloc(sizeof(int) * Size);
    SMPI_Allgather(&WorldRank, 1, SMPI_INT, WorldRanks, 1, SMPI_INT, comm);

    MPI_Comm_group(MPI_COMM_WORLD, &WorldGroup);
    MPI_Group_incl(WorldGroup, Size, WorldRanks, &CohortGroup);
    MPI_Comm_create_group(MPI_COMM_WORLD, CohortGroup, MPI_DP_COHORT_COMM_TAG, &CohortComm);
    MPI_Group_free(&CohortGroup);
    MPI_Group_free(&WorldGroup);
    free(WorldRanks);
    return CohortComm;
}

static void MpiReadReplyHandler(CManager cm, CMConnection conn, void *msg_v, void *client_Data,
                                attr_list attrs);

static void MpiReadRequestHandler(CManager cm, CMConnection conn, void *msg_v, void *client_Data,
                                  attr_list attrs);

/*****Public accessible functions********************************************/

/**
 * MpiInitReader.
 *
 * Called by the control plane collectively during the early stages of Open on
 * the reader side.  It should do whatever is necessary to initialize a new
 * reader-side data plane.  A pointer to per-reader-rank contact information
 * should be placed in *ReaderContactInfoPtr.  The structure of that
 * information should be described by DPInterface.ReaderContactFormats.
 */
static DP_RS_Stream MpiInitReader(CP_Services Svcs, void *CP_Stream, void **ReaderContactInfoPtr,
                                  struct _SstParams *Params, attr_list WriterContact,
                                  SstStats Stats)
{
    MpiStreamRD Stream = calloc(sizeof(struct _MpiStreamRD), 1);
    CManager cm = Svcs->getCManager(CP_Stream);
    SMPI_Comm comm = Svcs->getMPIComm(CP_Stream);
    CMFormat F;

    Stream->Stream.CP_Stream = CP_Stream;
    Stream->Stream.taskID = GetUniqueTaskId();
    Stream->Link.Stats = Stats;

    SMPI_Comm_rank(comm, &Stream->Stream.Rank);
    Stream->Stream.CohortComm = MpiCohortComm(comm);
    Stream->InterComm = MPI_COMM_NULL;

    /* add a handler for read reply messages */
    Stream->ReadRequestFormat = CMregister_format(cm, MpiReadRequestStructs);
    F = CMregister_format(cm, MpiReadReplyStructs);
    CMregister_handler(F, MpiReadReplyHandler, Svcs);

    /* Generate Contact info */
    snprintf(Stream->MyContactInfo.ContactString, MPI_DP_CONTACT_STRING_LEN, "Reader Rank %d",
             Stream->Stream.Rank);
    Stream->MyContactInfo.StreamRS = Stream;
    Stream->MyContactInfo.taskID = Stream->Stream.taskID;
    *ReaderContactInfoPtr = &Stream->MyContactInfo;

    Svcs->verbose(Stream->Stream.CP_Stream, DPTraceVerbose,
                  "MPI dataplane reader initialized, reader rank %d\n", Stream->Stream.Rank);

    return Stream;
}

/**
 * InitWriter
 *
 * Called by the control plane collectively during the early
 * stages of Open on the writer side.  It should do whatever is necessary to
 * initialize a new writer-side data plane.  This does *not* include creating
 * contact information per se.  That can be put off until InitWriterPerReader().
 */
static DP_WS_Stream MpiInitWriter(CP_Services Svcs, void *CP_Stream, struct _SstParams *Params,
                                  attr_list DPAttrs, SstStats Stats)
{
    MpiStreamWR Stream = calloc(sizeof(struct _MpiStreamWR), 1);
    CManager cm = Svcs->getCManager(CP_Stream);
    SMPI_Comm comm = Svcs->getMPIComm(CP_Stream);
    CMFormat F;

    /* Make MutexReaders to be recursive */
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&Stream->MutexReaders, &attr);

    pthread_rwlock_init(&Stream->LockTS, NULL);

    SMPI_Comm_rank(comm, &Stream->Stream.Rank);
    Stream->Stream.CohortComm = MpiCohortComm(comm);

    Stream->Stream.CP_Stream = CP_Stream;
    Stream->Stream.taskID = GetUniqueTaskId();
    STAILQ_INIT(&Stream->TimeSteps);
    TAILQ_INIT(&Stream->Readers);

    /* * add a handler for read request messages */
    F = CMregister_format(cm, MpiReadRequestStructs);
    CMregister_handler(F, MpiReadRequestHandler, Svcs);

    /* * register read reply message structure so we can send later */
    Stream->ReadReplyFormat = CMregister_format(cm, MpiReadReplyStructs);

    Svcs->verbose(CP_Stream, DPTraceVerbose, "MpiInitWriter initialized addr=%p\n", Stream);

    return (void *)Stream;
}

/**
 * InitWriterPerReader.
 *
 * Called by the control plane collectively when accepting a new reader
 * connection.  It receives the per-rank reader contact information (as created
 * on the connecting peer in InitReader) and should create its own
 * per-writer-rank contact information and place it in *writerContactInfoPtr.
 * The structure of that information should be described by
 * DPInterface.WriterContactFormats.
 */
static DP_WSR_Stream MpiInitWriterPerReader(CP_Services Svcs, DP_WS_Stream WS_Stream_v,
                                            int readerCohortSize, CP_PeerCohort PeerCohort,
                                            void **providedReaderInfo_v,
                                            void **WriterContactInfoPtr)
{
    MpiStreamWR StreamWR = (MpiStreamWR)WS_Stream_v;
    MpiStreamWPR StreamWPR = calloc(sizeof(struct _MpiStreamWPR), 1);
    MpiReaderContactInfo *providedReaderInfo = (MpiReaderContactInfo *)providedReaderInfo_v;

    /* only the root of MPI_Comm_accept needs a port */
    if (StreamWR->Stream.Rank == 0)
    {
        MPI_Open_port(MPI_INFO_NULL, StreamWPR->MpiPortName);
    }
    StreamWPR->InterComm = MPI_COMM_NULL;

    StreamWPR->StreamWR = StreamWR; /* pointer to writer struct */
    StreamWPR->Link.PeerCohort = PeerCohort;
    StreamWPR->Link.CohortSize = readerCohortSize;

    Svcs->verbose(StreamWR->Stream.CP_Stream, DPTraceVerbose,
                  "MPI dataplane WriterPerReader to be initialized\n");

    /* * Copy of writer contact information (original will not be preserved) */
    StreamWPR->CohortReaderInfo = malloc(sizeof(struct _MpiReaderContactInfo) * readerCohortSize);
    for (int i = 0; i < readerCohortSize; i++)
    {
        memcpy(&StreamWPR->CohortReaderInfo[i], providedReaderInfo[i],
               sizeof(struct _MpiReaderContactInfo));
    }

    pthread_mutex_lock(&StreamWR->MutexReaders);
    TAILQ_INSERT_TAIL(&StreamWR->Readers, StreamWPR, entries);
    pthread_mutex_unlock(&StreamWR->MutexReaders);

    /* Prepare ContactInfo */
    int Rank;
    SMPI_Comm comm = Svcs->getMPIComm(StreamWR->Stream.CP_Stream);
    SMPI_Comm_rank(comm, &Rank);
    snprintf(StreamWPR->MyContactInfo.ContactString, MPI_DP_CONTACT_STRING_LEN,
             "Writer Rank %d, test contact", Rank);

    StreamWPR->MyContactInfo.StreamWPR = StreamWPR;
    StreamWPR->MyContactInfo.taskID = StreamWR->Stream.taskID;
    StreamWPR->MyContactInfo.PortName = StreamWPR->MpiPortName;
    *WriterContactInfoPtr = &StreamWPR->MyContactInfo;

    return StreamWPR;
}

/**
 * MpiConnectWriterPerReader.
 *
 * Called by the control plane collectively on the writer side after the reader
 * has been sent the writer contact information.  The writer ranks accept the
 * connection that the reader ranks make in MpiProvideWriterDataToReader.
 * Skipped when a reader rank shares a process with a writer rank: the groups of
 * an intercommunicator must be disjoint, and those reads are served locally.
 */
static void MpiConnectWriterPerReader(CP_Services Svcs, DP_WSR_Stream WSR_Stream_v)
{
    MpiStreamWPR StreamWPR = (MpiStreamWPR)WSR_Stream_v;
    MpiStreamWR StreamWR = StreamWPR->StreamWR;
    SMPI_Comm comm = Svcs->getMPIComm(StreamWR->Stream.CP_Stream);

    int Local = 0, AnyLocal = 0;
    for (int i = 0; i < StreamWPR->Link.CohortSize; i++)
    {
        if (StreamWPR->CohortReaderInfo[i].taskID == StreamWR->Stream.taskID)
        {
            Local = 1;
        }
    }
    SMPI_Allreduce(&Local, &AnyLocal, 1, SMPI_INT, SMPI_MAX, comm);
    if (AnyLocal)
    {
        Svcs->verbose(StreamWR->Stream.CP_Stream, DPSummaryVerbose,
                      "MPI dataplane: reader shares a process with the writer, "
                      "only same-process reads are possible\n");
        return;
    }

    MPI_Comm_accept(StreamWPR->MpiPortName, MPI_INFO_NULL, 0, StreamWR->Stream.CohortComm,
                    &StreamWPR->InterComm);
    Svcs->verbose(StreamWR->Stream.CP_Stream, DPTraceVerbose,
                  "MpiConnectWriterPerReader: accepted reader cohort of size %d\n",
                  StreamWPR->Link.CohortSize);
}

/**
 * MpiProvideWriterDataToReader
 *
 * This function is the last step of the Writer/Reader handshake, this is
 * called after MpiInitWriterPerReader is invoked at the writer side. This
 * function recieves the WriterContactInfo created at MpiInitWriterPerReader in
 * providedWriterInfo_v argument.
 */
static void MpiProvideWriterDataToReader(CP_Services Svcs, DP_RS_Stream RS_Stream_v,
                                         int writerCohortSize, CP_PeerCohort PeerCohort,
                                         void **providedWriterInfo_v)
{
    MpiStreamRD StreamRS = (MpiStreamRD)RS_Stream_v;
    MpiWriterContactInfo *providedWriterInfo = (MpiWriterContactInfo *)providedWriterInfo_v;

    StreamRS->Link.PeerCohort = PeerCohort;
    StreamRS->Link.CohortSize = writerCohortSize;

    /* * Copy of writer contact information (original will not be preserved) */
    StreamRS->CohortWriterInfo = malloc(sizeof(struct _MpiWriterContactInfo) * writerCohortSize);
    int Local = 0, AnyLocal = 0;
    for (int i = 0; i < writerCohortSize; i++)
    {
        memcpy(&StreamRS->CohortWriterInfo[i], providedWriterInfo[i],
               sizeof(struct _MpiWriterContactInfo));
        /* the port name storage is not preserved, it is only used below */
        StreamRS->CohortWriterInfo[i].PortName = NULL;
        if (providedWriterInfo[i]->taskID == StreamRS->Stream.taskID)
        {
            Local = 1;
        }
    }

    /* must match the check in MpiConnectWriterPerReader */
    SMPI_Allreduce(&Local, &AnyLocal, 1, SMPI_INT, SMPI_MAX,
                   Svcs->getMPIComm(StreamRS->Stream.CP_Stream));
    if (AnyLocal)
    {
        return;
    }

    MPI_Comm_connect(providedWriterInfo[0]->PortName, MPI_INFO_NULL, 0, StreamRS->Stream.CohortComm,
                     &StreamRS->InterComm);
    Svcs->verbose(StreamRS->Stream.CP_Stream, DPTraceVerbose,
                  "MpiProvideWriterDataToReader: connected to writer cohort of size %d\n",
                  writerCohortSize);
}

/**
 * LoadTimeStep
 */
static char *LoadTimeStep(MpiStreamWR Stream, size_t TimeStep)
{
    TimeStepsEntry Entry = NULL;
    char *Data = NULL;

    pthread_rwlock_rdlock(&Stream->LockTS);
    STAILQ_FOREACH(Entry, &Stream->TimeSteps, entries)
    {
        if (Entry->TimeStep == TimeStep)
        {
            break;
        }
    }
    pthread_rwlock_unlock(&Stream->LockTS);

    if (Entry && Entry->Data)
    {
        Data = Entry->Data->block;
    }

    return Data;
}

/**
 * MpiReadRemoteMemory.
 *
 * Called by the control plane on the reader side to request that timestep data
 * from the writer side, identified by Rank, TimeStep, starting at a particular
 * Offset and continuing for Length, be placed into a local Buffer.  The
 * DP_TimeStepInfo value will be the per-rank per-timestep information that was
 * created during ProvideTimeStep by that writer rank for that timestep.
 * This is an asyncronous request in that it need not be completed before this
 * call returns.  The void* return value will later be passed to a
 * WaitForCompletion call and should represent a completion handle.
 */
static void *MpiReadRemoteMemory(CP_Services Svcs, DP_RS_Stream Stream_v, int Rank, size_t TimeStep,
                                 size_t Offset, size_t Length, void *Buffer, void *DP_TimeStepInfo)
{
    /* DP_RS_Stream is the return from InitReader */
    MpiStreamRD Stream = (MpiStreamRD)Stream_v;
    CManager cm = Svcs->getCManager(Stream->Stream.CP_Stream);
    MpiCompletionHandle ret = calloc(sizeof(struct _MpiCompletionHandle), 1);

    MpiWriterContactInfo TargetContact = &Stream->CohortWriterInfo[Rank];

    Svcs->verbose(Stream->Stream.CP_Stream, DPTraceVerbose,
                  "Reader (rank %d) requesting to read remote memory for TimeStep %d "
                  "from Rank %d, StreamWPR =%p, Offset=%d, Length=%d\n",
                  Stream->Stream.Rank, TimeStep, Rank, TargetContact->StreamWPR, Offset, Length);

    /* send request to appropriate writer */
    struct _MpiReadRequestMsg ReadRequestMsg = {.Length = Length,
                                                .NotifyCondition = CMCondition_get(cm, NULL),
                                                .Offset = Offset,
                                                .RequestingRank = Stream->Stream.Rank,
                                                .StreamRS = Stream,
                                                .StreamWPR = TargetContact->StreamWPR,
                                                .TimeStep = TimeStep};

    ret->ReadRequest = ReadRequestMsg;
    ret->Buffer = Buffer;
    ret->cm = cm;
    ret->CPStream = Stream->Stream.CP_Stream;
    ret->DestinationRank = Rank;
    ret->CommType = (TargetContact->taskID == Stream->Stream.taskID) ? MPI_DP_LOCAL : MPI_DP_REMOTE;
    if (ret->CommType == MPI_DP_REMOTE && Stream->InterComm == MPI_COMM_NULL)
    {
        Svcs->verbose(Stream->Stream.CP_Stream, DPCriticalVerbose,
                      "MPI dataplane: cannot read from writer rank %d, a stream whose readers and "
                      "writers share some processes only supports same-process reads\n",
                      Rank);
        ret->CommType = MPI_DP_UNREACHABLE;
    }

    if (ret->CommType == MPI_DP_REMOTE)
    {
        CMCondition_set_client_data(cm, ReadRequestMsg.NotifyCondition, ret);
        Svcs->sendToPeer(Stream->Stream.CP_Stream, Stream->Link.PeerCohort, Rank,
                         Stream->ReadRequestFormat, &ReadRequestMsg);

        Svcs->verbose(Stream->Stream.CP_Stream, DPTraceVerbose,
                      "ReadRemoteMemory: Send to server, Link.CohortSize=%d\n",
                      Stream->Link.CohortSize);
    }

    return ret;
}

/**
 * WaitForCompletion.
 *
 * Called by the control plane on the reader side with a Handle that is the
 * return value of a prior ReadRemoteMemory call. This call should not return
 * until that particular remote memory read is complete and the buffer is full.
 * A zero return means that the read failed and will result in a (hopefully
 * orderly) shutdown of the stream.
 *
 * If the writer exists in the same process as the reader a local direct read
 * is attempted.
 */
static int MpiWaitForCompletion(CP_Services Svcs, void *Handle_v)
{
    const MpiCompletionHandle Handle = (MpiCompletionHandle)Handle_v;
    const struct _MpiReadRequestMsg Request = Handle->ReadRequest;
    int Ret = 0;

    Svcs->verbose(Handle->CPStream, DPTraceVerbose,
                  "Waiting for completion of memory read to rank %d, condition %d,"
                  "timestep=%d, is_local=%d\n",
                  Handle->DestinationRank, Request.NotifyCondition, Request.TimeStep,
                  Handle->CommType);

    // If possible, read locally
    if (Handle->CommType == MPI_DP_LOCAL)
    {
        const MpiStreamWR StreamWR = ((MpiStreamWPR)Request.StreamWPR)->StreamWR;
        char *LoadedBuffer = LoadTimeStep(StreamWR, Request.TimeStep);
        if (LoadedBuffer)
        {
            memcpy(Handle->Buffer, LoadedBuffer + Request.Offset, Request.Length);
        }
        Ret = (LoadedBuffer != NULL);
    }
    else if (Handle->CommType == MPI_DP_UNREACHABLE)
    {
        Ret = 0;
    }
    // Otherwise, wait for remote read
    else
    {
        Ret = CMCondition_wait(Handle->cm, Request.NotifyCondition);
    }

    // Display result
    if (Ret)
    {
        Svcs->verbose(Handle->CPStream, DPTraceVerbose,
                      "Memory read to rank %d with condition %d and"
                      "length %zu has completed\n",
                      Handle->DestinationRank, Request.NotifyCondition, Request.Length);
    }
    else
    {
        Svcs->verbose(Handle->CPStream, DPCriticalVerbose,
                      "Remote memory read to rank %d with condition %d has FAILED"
                      "because of "
                      "writer failure\n",
                      Handle->DestinationRank, Request.NotifyCondition);
    }

    free(Handle);
    return Ret;
}

/**
 * MpiReadRequestHandler.
 *
 * This function is invoked at the writer side when a read request arrives, this
 * is message is sent from MpiReadRemoteMemory. This function should noisily
 * fail if the requested timestep is not found.
 */
static void MpiReadRequestHandler(CManager cm, CMConnection conn, void *msg_v, void *client_Data,
                                  attr_list attrs)
{
    MpiReadRequestMsg ReadRequestMsg = (MpiReadRequestMsg)msg_v;
    MpiStreamWPR StreamWPR = ReadRequestMsg->StreamWPR;
    MpiStreamWR StreamWR = StreamWPR->StreamWR;
    CP_Services Svcs = (CP_Services)client_Data;

    Svcs->verbose(StreamWR->Stream.CP_Stream, DPTraceVerbose,
                  "MpiReadRequestHandler:"
                  "read request from reader=%d,ts=%d,off=%d,len=%d\n",
                  ReadRequestMsg->RequestingRank, ReadRequestMsg->TimeStep, ReadRequestMsg->Offset,
                  ReadRequestMsg->Length);

    PERFSTUBS_TIMER_START_FUNC(timer);

    char *RequestedData = LoadTimeStep(StreamWR, ReadRequestMsg->TimeStep);

    if (!RequestedData)
    {
        PERFSTUBS_TIMER_STOP_FUNC(timer);
        Svcs->verbose(StreamWR->Stream.CP_Stream, DPCriticalVerbose,
                      "Failed to read TimeStep %ld, not found\n", ReadRequestMsg->TimeStep);
        return;
    }

    struct _MpiReadReplyMsg ReadReplyMsg = {
        .TimeStep = ReadRequestMsg->TimeStep,
        .DataLength = ReadRequestMsg->Length,
        .StreamRS = ReadRequestMsg->StreamRS,
        .NotifyCondition = ReadRequestMsg->NotifyCondition,
    };

    Svcs->verbose(StreamWR->Stream.CP_Stream, DPTraceVerbose,
                  "MpiReadRequestHandler: Replying reader=%d\n", ReadRequestMsg->RequestingRank);

    Svcs->sendToPeer(StreamWR->Stream.CP_Stream, StreamWPR->Link.PeerCohort,
                     ReadRequestMsg->RequestingRank, StreamWR->ReadReplyFormat, &ReadReplyMsg);

    // Send the actual Data using MPI
    MPI_Send(RequestedData + ReadRequestMsg->Offset, ReadRequestMsg->Length, MPI_CHAR,
             ReadRequestMsg->RequestingRank, ReadRequestMsg->NotifyCondition, StreamWPR->InterComm);

    PERFSTUBS_TIMER_STOP_FUNC(timer);
}

/**
 * MpiReadReplyHandler.
 *
 * This is invoked at the Reader side when a reply is ready to be read.
 */
static void MpiReadReplyHandler(CManager cm, CMConnection conn, void *msg_v, void *client_Data,
                                attr_list attrs)
{
    PERFSTUBS_TIMER_START_FUNC(timer);
    MpiReadReplyMsg ReadReplyMsg = (MpiReadReplyMsg)msg_v;
    MpiStreamRD StreamRS = ReadReplyMsg->StreamRS;
    CP_Services Svcs = (CP_Services)client_Data;
    MpiCompletionHandle Handle = CMCondition_get_client_data(cm, ReadReplyMsg->NotifyCondition);

    Svcs->verbose(StreamRS->Stream.CP_Stream, DPTraceVerbose,
                  "MpiReadReplyHandler: Read recv from rank=%d,condition=%d,size=%d\n",
                  Handle->DestinationRank, ReadReplyMsg->NotifyCondition, ReadReplyMsg->DataLength);

    MPI_Recv(Handle->Buffer, ReadReplyMsg->DataLength, MPI_CHAR, Handle->DestinationRank,
             ReadReplyMsg->NotifyCondition, StreamRS->InterComm, MPI_STATUS_IGNORE);

    StreamRS->Link.Stats->DataBytesReceived += ReadReplyMsg->DataLength;

    /*
     * Signal the condition to wake the reader if they are waiting.
     */
    CMCondition_signal(cm, ReadReplyMsg->NotifyCondition);
    PERFSTUBS_TIMER_STOP_FUNC(timer);
}

/**
 * ProvideTimeStep.
 *
 * Called by the control plane collectively on the writer side to "give" the
 * data plane new data that is should then serve to the readers.  DP must do
 * everything necessary here to allow future service (until ReleaseTimeStep is
 * called).  The DP can create per-timestep per-rank identifying information
 * that will be placed in the timestep metadata and provided to the reader
 * during remote read requests.  A pointer to this contact information should
 * be placed in *TimeStepInfoPtr.  This structure should be described by
 * DPInterface.TimeStepInfoFormats.
 *
 */
static void MpiProvideTimeStep(CP_Services Svcs, DP_WS_Stream Stream_v, struct _SstData *Data,
                               struct _SstData *LocalMetadata, size_t TimeStep,
                               void **TimeStepInfoPtr)
{
    MpiStreamWR Stream = (MpiStreamWR)Stream_v;
    TimeStepsEntry Entry = calloc(sizeof(struct _TimeStepsEntry), 1);

    Entry->Data = malloc(sizeof(struct _SstData));
    memcpy(Entry->Data, Data, sizeof(struct _SstData));
    Entry->TimeStep = TimeStep;

    pthread_rwlock_wrlock(&Stream->LockTS);
    STAILQ_INSERT_TAIL(&Stream->TimeSteps, Entry, entries);
    pthread_rwlock_unlock(&Stream->LockTS);
}

/**
 * ReleaseTimeStep.
 *
 * Called by the control plane collectively on the writer side to tell the data
 * plane that a particular timestep is no longer required and any resources
 * devoted to serving it can be released.
 */
static void MpiReleaseTimeStep(CP_Services Svcs, DP_WS_Stream Stream_v, size_t TimeStep)
{
    MpiStreamWR Stream = (MpiStreamWR)Stream_v;

    Svcs->verbose(Stream->Stream.CP_Stream, DPTraceVerbose, "Releasing timestep %ld\n", TimeStep);

    pthread_rwlock_rdlock(&Stream->LockTS);
    TimeStepsEntry EntryToDelete = STAILQ_FIRST(&Stream->TimeSteps);
    pthread_rwlock_unlock(&Stream->LockTS);

    // Optimal pathway
    if (EntryToDelete && EntryToDelete->TimeStep == TimeStep)
    {
        pthread_rwlock_wrlock(&Stream->LockTS);
        STAILQ_REMOVE_HEAD(&Stream->TimeSteps, entries);
        pthread_rwlock_unlock(&Stream->LockTS);
    }
    else // General pathway
    {
        EntryToDelete = NULL;

        pthread_rwlock_rdlock(&Stream->LockTS);
        STAILQ_FOREACH(EntryToDelete, &Stream->TimeSteps, entries)
        {
            if (EntryToDelete->TimeStep == TimeStep)
            {
                break;
            }
        }
        pthread_rwlock_unlock(&Stream->LockTS);
        if (EntryToDelete)
        {
            pthread_rwlock_wrlock(&Stream->LockTS);
            STAILQ_REMOVE(&Stream->TimeSteps, EntryToDelete, _TimeStepsEntry, entries);
            pthread_rwlock_unlock(&Stream->LockTS);
        }
    }

    if (EntryToDelete)
    {
        free(EntryToDelete->Data);
        free(EntryToDelete);
    }
}

/**
 * MpiGetPriority.
 *
 * When MPI is initialized with MPI_THREAD_MULTIPLE this data-plane should have
 * highest priority
 */
static int MpiGetPriority(CP_Services Svcs, void *CP_Stream, struct _SstParams *Params)
{
    char *ReasonMsg = NULL;
    int ReturnValue = 10;
    int IsInitialized = 0;
    MPI_Initialized(&IsInitialized);
    if (IsInitialized)
    {
        int Provided = 0;
        MPI_Query_thread(&Provided);
        if (Provided == MPI_THREAD_MULTIPLE)
        {
#if defined(ADIOS2_SST_HAVE_MPI_DP_HEURISTICS_PASSED)
            ReasonMsg = strdup("Heuristics determined good compatibility");
            ReturnValue = 10;
#else
            ReasonMsg = strdup("Heuristics determined poor compatibility");
            ReturnValue = 0;
#endif
        }
        else
        {
            ReasonMsg = strdup("MPI_THREAD_MULTIPLE not supported by MPI");
            ReturnValue = -1;
        }
    }
    else
    {
        ReasonMsg = strdup("MPI_Initialized() failed");
        ReturnValue = -1;
    }

    Svcs->verbose(CP_Stream, DPSummaryVerbose, "mpi_dp priority=%d since: %s.", ReturnValue,
                  ReasonMsg);

    free(ReasonMsg);

    return ReturnValue;
}

/**
 * MpiNotifyConnFailure
 */
static void MpiNotifyConnFailure(CP_Services Svcs, DP_RS_Stream Stream_v, int FailedPeerRank)
{
    /* DP_RS_Stream is the return from InitReader */
    MpiStreamRD Stream = (MpiStreamRD)Stream_v;
    Svcs->verbose(Stream->Stream.CP_Stream, DPTraceVerbose,
                  "received notification that writer peer "
                  "%d has failed, failing any pending "
                  "requests\n",
                  FailedPeerRank);
}

/** MpiDisconnectWriterPerReader.
 *
 * This is called whenever a reader disconnects from a writer, possibly on the
 * network thread and not at the same time on every writer rank.  It frees the
 * intercommunicator but no other data structure.  MPI_Comm_disconnect would
 * block until every reader and writer rank called it, so it is not used.
 */
static void MpiDisconnectWriterPerReader(CP_Services Svcs, DP_WSR_Stream WSR_Stream_v)
{
    MpiStreamWPR StreamWPR = (MpiStreamWPR)WSR_Stream_v;
    MpiStreamWR StreamWR = StreamWPR->StreamWR;

    const int CohortSize = StreamWPR->Link.CohortSize;

    Svcs->verbose(StreamWR->Stream.CP_Stream, DPTraceVerbose,
                  "MpiDisconnectWriterPerReader invoked [rank:%d;cohortSize:%d]\n", CohortSize,
                  StreamWR->Stream.Rank);

    if (StreamWPR->InterComm != MPI_COMM_NULL)
    {
        MPI_Comm_free(&StreamWPR->InterComm);
    }
}

/**
 * MpiDestroyWriterPerReader.
 *
 * This is called by the MpiDestroyWriter function. This function will free any resource
 * allocated to the particulare WriterPerReader instance (StreamWPR).
 */
static void MpiDestroyWriterPerReader(CP_Services Svcs, DP_WSR_Stream WSR_Stream_v)
{
    MpiStreamWPR StreamWPR = (MpiStreamWPR)WSR_Stream_v;
    MpiStreamWR StreamWR = StreamWPR->StreamWR;

    const int CohortSize = StreamWPR->Link.CohortSize;

    Svcs->verbose(StreamWR->Stream.CP_Stream, DPTraceVerbose,
                  "MpiDestroyWriterPerReader invoked [rank:%d;cohortSize:%d]", CohortSize,
                  StreamWR->Stream.Rank);

    if (StreamWPR->InterComm != MPI_COMM_NULL)
    {
        MPI_Comm_free(&StreamWPR->InterComm);
    }
    if (StreamWR->Stream.Rank == 0)
    {
        MPI_Close_port(StreamWPR->MpiPortName);
    }

    free(StreamWPR->CohortReaderInfo);

    pthread_mutex_lock(&StreamWR->MutexReaders);
    TAILQ_REMOVE(&StreamWR->Readers, StreamWPR, entries);
    pthread_mutex_unlock(&StreamWR->MutexReaders);
    free(StreamWPR);
}

/**
 * MpiDestroyWriter
 */
static void MpiDestroyWriter(CP_Services Svcs, DP_WS_Stream WS_Stream_v)
{
    MpiStreamWR StreamWR = (MpiStreamWR)WS_Stream_v;

    Svcs->verbose(StreamWR->Stream.CP_Stream, DPTraceVerbose,
                  "MpiDestroyWriter invoked [rank:%d]\n", StreamWR->Stream.Rank);

    pthread_mutex_lock(&StreamWR->MutexReaders);
    while (!TAILQ_EMPTY(&StreamWR->Readers))
    {
        MpiStreamWPR Stream = TAILQ_FIRST(&StreamWR->Readers);
        MpiDestroyWriterPerReader(Svcs, Stream);
    }
    pthread_mutex_unlock(&StreamWR->MutexReaders);

    pthread_rwlock_wrlock(&StreamWR->LockTS);
    while (!STAILQ_EMPTY(&StreamWR->TimeSteps))
    {
        TimeStepsEntry Entry = STAILQ_FIRST(&StreamWR->TimeSteps);
        STAILQ_REMOVE_HEAD(&StreamWR->TimeSteps, entries);
        free(Entry->Data);
        free(Entry);
    }
    pthread_rwlock_unlock(&StreamWR->LockTS);

    pthread_mutex_destroy(&StreamWR->MutexReaders);
    pthread_rwlock_destroy(&StreamWR->LockTS);
    MPI_Comm_free(&StreamWR->Stream.CohortComm);
    free(StreamWR);
}

/**
 * MpiDestroyReader
 */
static void MpiDestroyReader(CP_Services Svcs, DP_RS_Stream RS_Stream_v)
{
    MpiStreamRD StreamRS = (MpiStreamRD)RS_Stream_v;

    Svcs->verbose(StreamRS->Stream.CP_Stream, DPTraceVerbose,
                  "MpiDestroyReader invoked [rank:%d]\n", StreamRS->Stream.Rank);

    if (StreamRS->InterComm != MPI_COMM_NULL)
    {
        MPI_Comm_free(&StreamRS->InterComm);
    }
    MPI_Comm_free(&StreamRS->Stream.CohortComm);
    free(StreamRS->CohortWriterInfo);
    free(StreamRS);
}

extern CP_DP_Interface LoadMpiDP()
{
    static struct _CP_DP_Interface mpiDPInterface = {
        .ReaderContactFormats = MpiReaderContactStructs,
        .WriterContactFormats = MpiWriterContactStructs,
        .initReader = MpiInitReader,
        .initWriter = MpiInitWriter,
        .initWriterPerReader = MpiInitWriterPerReader,
        .provideWriterDataToReader = MpiProvideWriterDataToReader,
        .connectWriterPerReader = MpiConnectWriterPerReader,
        .readRemoteMemory = (CP_DP_ReadRemoteMemoryFunc)MpiReadRemoteMemory,
        .waitForCompletion = MpiWaitForCompletion,
        .provideTimestep = (CP_DP_ProvideTimestepFunc)MpiProvideTimeStep,
        .releaseTimestep = MpiReleaseTimeStep,
        .getPriority = MpiGetPriority,
        .destroyReader = MpiDestroyReader,
        .destroyWriter = MpiDestroyWriter,
        .destroyWriterPerReader = MpiDisconnectWriterPerReader,
        .notifyConnFailure = MpiNotifyConnFailure,
    };

    mpiDPInterface.DPName = "mpi";
    return &mpiDPInterface;
}
