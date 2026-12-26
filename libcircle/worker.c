/**
 * @file
 *
 * The abstraction of a worker process.
 */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <time.h>
#include <unistd.h>
#include <mpi.h>

#include "log.h"
#include "libcircle.h"
#include "token.h"
#include "lib.h"
#include "worker.h"

CIRCLE_handle queue_handle;

extern CIRCLE_input_st CIRCLE_INPUT_ST;
int8_t CIRCLE_ABORT_FLAG = 0;

/* Write a last instrumentation sample on the way out of a failing rank.
 * Defined with the rest of the instrumentation below; declared here
 * because the MPI error handler is the first thing that needs it. */
static void CIRCLE_instr_flush(void);

/*
 * Define as described in gethostent(3) for backwards compatibility.
 */
#ifndef h_addr
#define h_addr h_addr_list[0]
#endif /* h_addr */

/**
 * @brief Function to be called in the event of an MPI error.
 *
 * This function get registered with MPI to be called
 * in the event of an MPI Error.  It attempts
 * to checkpoint.
 */
#pragma GCC diagnostic ignored "-Wunused-parameter"
static void CIRCLE_MPI_error_handler(MPI_Comm* comm, int* err, ...)
{
    char name[MPI_MAX_OBJECT_NAME];
    int namelen;
    MPI_Comm_get_name(*comm, name, &namelen);

    if(*err == LIBCIRCLE_MPI_ERROR) {
        LOG(CIRCLE_LOG_ERR, "Libcircle received abort signal, checkpointing.");
    }
    else {
        char error[MPI_MAX_ERROR_STRING];
        int error_len = 0;
        MPI_Error_string(*err, error, &error_len);
        LOG(CIRCLE_LOG_ERR, "MPI Error in Comm [%s]: %s", name, error);
        LOG(CIRCLE_LOG_ERR, "Libcircle received MPI error, checkpointing.");
    }

    /* record what this rank was holding before we abandon it */
    CIRCLE_instr_flush();

    CIRCLE_checkpoint();
    exit(EXIT_FAILURE);
}
#pragma GCC diagnostic warning "-Wunused-parameter"

/**
 * Wrapper for pushing an element on the queue
 *
 */
static int8_t CIRCLE_enqueue(char* element)
{
    return CIRCLE_internal_queue_push(CIRCLE_INPUT_ST.queue, element);
}

/**
 * Wrapper for popping an element
 */
static int8_t CIRCLE_dequeue(char* element)
{
    return CIRCLE_internal_queue_pop(CIRCLE_INPUT_ST.queue, element);
}

/**
 * Wrapper for getting the local queue size
 */
static uint32_t CIRCLE_local_queue_size(void)
{
    return (uint32_t)CIRCLE_INPUT_ST.queue->count;
}

/**
 * Wrapper for reading in restart files
 */
int8_t _CIRCLE_read_restarts(void)
{
    return CIRCLE_internal_queue_read(CIRCLE_INPUT_ST.queue, \
                                      CIRCLE_global_rank);
}

/**
 * Wrapper for checkpointing
 */
int8_t _CIRCLE_checkpoint(void)
{
    return CIRCLE_internal_queue_write(CIRCLE_INPUT_ST.queue, \
                                       CIRCLE_global_rank);
}

/**
 * Initializes all variables local to a rank
 */
static void CIRCLE_init_local_state(MPI_Comm comm, CIRCLE_state_st* local_state)
{
    /* get our rank and number of ranks in communicator */
    int rank, size;
    MPI_Comm_rank(comm, &rank);
    MPI_Comm_size(comm, &size);

    /* set rank and size in state */
    local_state->comm = CIRCLE_INPUT_ST.comm;
    local_state->rank = rank;
    local_state->size = size;

    /* start the termination token on rank 0 */
    local_state->token_is_local = 0;

    if(rank == 0) {
        local_state->token_is_local = 1;
    }

    /* identify ranks for the token ring */
    local_state->token_src  = (rank - 1 + size) % size;
    local_state->token_dest = (rank + 1 + size) % size;

    /* initialize token state */
    local_state->token_proc     = WHITE;
    local_state->token_buf      = BLACK;
    local_state->token_send_req = MPI_REQUEST_NULL;

    /* allocate memory for our offset arrays */
    int32_t offsets = CIRCLE_INPUT_ST.queue->str_count;
    local_state->offsets_count = offsets;
    local_state->offsets_recv_buf = (int*) calloc((size_t)offsets, sizeof(int));

    /* allocate array for work request */
    size_t array_elems = (size_t) size;
    local_state->requestors = (int*) malloc(sizeof(int) * array_elems);

    /* randomize the first task we request work from */
    local_state->seed = (unsigned) rank;
    CIRCLE_get_next_proc(local_state);

    /* initialize work request state */
    local_state->work_requested = 0;
    local_state->work_request_req = MPI_REQUEST_NULL;

    /* initialize state used to track non-blocking sends */
    local_state->send_count    = 0;
    local_state->send_capacity = 0;
    local_state->send_reqs     = NULL;
    local_state->send_bufs     = NULL;
    local_state->send_sizes    = NULL;
    local_state->send_bytes    = 0;

    /* determine whether we are using tree-based or circle-based
     * termination detection */
    local_state->term_tree_enabled = 0;
    if(CIRCLE_INPUT_ST.options & CIRCLE_TERM_TREE) {
        local_state->term_tree_enabled = 1;
    }

    /* create our collective tree */
    int tree_width = CIRCLE_INPUT_ST.tree_width;
    CIRCLE_tree_init(rank, size, tree_width, local_state->comm, &local_state->tree);

    /* init state for progress reduction operations */
    local_state->reduce_enabled = 0;
    double secs = (double) CIRCLE_INPUT_ST.reduce_period;
    if(secs > 0.0) {
        local_state->reduce_enabled = 1;
    }
    local_state->reduce_time_last     = MPI_Wtime();
    local_state->reduce_time_interval = secs;
    local_state->reduce_outstanding   = 0;

    /* init state for cleanup barrier operations */
    local_state->barrier_started = 0;
    local_state->barrier_up      = 0;
    local_state->barrier_replies = 0;

    /* init state for termination allreduce operations */
    local_state->work_outstanding = 0;
    local_state->term_flag    = 1;
    local_state->term_up      = 0;
    local_state->term_replies = 0;

    /* init state for abort broadcast tree */
    local_state->abort_state       = 0;
    local_state->abort_outstanding = 0;

    /* compute number of MPI requets we'll use in abort
     * (parent + num_children)*2 for one isend/irecv each */
    int num_req = local_state->tree.children;
    if(local_state->tree.parent_rank != MPI_PROC_NULL) {
        num_req++;
    }
    num_req *= 2;

    local_state->abort_num_req = num_req;
    local_state->abort_req     = (MPI_Request*) calloc((size_t)num_req, sizeof(MPI_Request));

    int i;
    for(i = 0; i < num_req; i++) {
        local_state->abort_req[i] = MPI_REQUEST_NULL;
    }

    /* initalize counters */
    local_state->local_objects_processed = 0;
    local_state->local_work_requested    = 0;
    local_state->local_no_work_received  = 0;

    /* the instrumentation is set up in CIRCLE_work_loop, which is the only
     * place that reads these, but the state above us is an uninitialized
     * stack variable, so close the gate before anything can look at it */
    local_state->instr_enabled    = 0;
    local_state->instr_stdout     = 0;
    local_state->metrics_enabled  = 0;
    local_state->metrics_keep     = 0;

    return;
}

/* provides address of pointer, and if value of pointer is not NULL,
 * frees memory and sets pointer value to NULL */
void CIRCLE_free(void* pptr)
{
    void** ptr = (void**) pptr;

    if(ptr != NULL) {
        if(*ptr != NULL) {
            free(*ptr);
            *ptr = NULL;
        }
    }

    return;
}

/**
 * Free memory associated with state
 */
static void CIRCLE_finalize_local_state(CIRCLE_state_st* local_state)
{
    CIRCLE_tree_free(&local_state->tree);
    CIRCLE_worksend_free(local_state);
    CIRCLE_free(&local_state->abort_req);
    CIRCLE_free(&local_state->offsets_recv_buf);
    CIRCLE_free(&local_state->requestors);
    return;
}

/**
 * @brief Function that actually does work, calls user callback.
 *
 * This is the main body of execution.
 *
 * - For every work loop execution, the following happens:
 *     -# Check for work requests from other ranks.
 *     -# If this rank doesn't have work, ask a random rank for work.
 *     -# If this rank has work, call the user callback function.
 *     -# If after requesting work, this rank still doesn't have any,
 *        check for termination conditions.
 */
/**
 * Emit one per-rank work-distribution instrumentation line.
 *
 * Controlled entirely by the CIRCLE_INSTRUMENT environment variable, which
 * gives the sample interval in seconds; a value <= 0 disables everything.
 * Fields: qdepth (current local queue depth), processed (lifetime items this
 * rank completed) with per-interval delta/rate, req/nowork (work requests we
 * sent and "no work" replies we got), shared_* (work we handed to peers),
 * recv_* (work we received from peers), and cbfrac (fraction of this interval
 * spent inside the process callback -- high values mean the rank is too busy
 * doing work to service steal requests). The shared and recv counters are
 * lifetime totals; diff consecutive lines for per-interval values.
 *
 * The qmax_* and sendbuf_max fields are lifetime high water marks of what
 * the queue cost this rank, for sizing a job's memory:
 *   qmax_items   most items held on the local queue at once
 *   qmax_bytes   most string pool bytes in use at once.  Handing work to a
 *                peer drops the item count but does not rewind the pool, so
 *                this can exceed what qmax_items implies
 *   qmax_alloc   most memory the queue allocated at once, pool capacity plus
 *                the string offset array.  This is what the rank paid
 *   sendbuf_max  most bytes held at once by transfers still in flight, which
 *                are copies on top of the queue
 * Take the maximum over the FINAL lines of all ranks for the job's peak.
 *
 * rss and rss_hwm report the whole process, not just the queue: rss is what
 * the rank is resident in now and rss_hwm the most it has ever been, both in
 * bytes, read from /proc/self/status.  Compare them against qmax_alloc and
 * sendbuf_max to see how much of a rank's memory libcircle actually accounts
 * for.  Both read 0 where the kernel does not report them.
 *
 * heap and heap_mmap split that total by where it came from: heap is the
 * bytes this rank has allocated and not yet freed, heap_mmap the bytes glibc
 * took straight from mmap for large blocks.  An rss far above heap+heap_mmap
 * is memory nothing in this process allocated -- the MPI library, the page
 * cache behind a mapped file, or the kernel.  Both read 0 off glibc.
 *
 * host= identifies the node this rank landed on (slurm places tasks freely,
 * so rank->node is not predictable); captured once in CIRCLE_work_loop.
 */
/* glibc 2.33 added mallinfo2; the older mallinfo returns int fields that
 * wrap past 2 GiB, which is exactly the range we care about, so we report
 * zeros rather than wrong numbers where it is missing. */
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
#include <malloc.h>
#define CIRCLE_HAVE_MALLINFO2 1
#endif

static char CIRCLE_instr_host[256] = "";

/* The state of the rank currently inside CIRCLE_work_loop, so that the MPI
 * error handler can flush a last sample on its way to exit(); NULL when no
 * work loop is running.  There is one worker per process, so one pointer. */
static CIRCLE_state_st* CIRCLE_instr_state = NULL;

/* Memory readings, taken once per sample and shared by both sinks.  The
 * valid flags matter for Prometheus: a metric that is simply absent reads
 * as "this platform does not report it", while a zero reads as a measured
 * zero and would quietly drag an average down. */
typedef struct {
    uint64_t rss;        /* bytes this rank is resident in now */
    uint64_t rss_hwm;    /* most bytes it has ever been resident in */
    int      rss_valid;  /* 0 where /proc/self/status is unavailable */
    uint64_t heap;       /* bytes allocated and not yet freed */
    uint64_t heap_mmap;  /* bytes glibc took straight from mmap */
    int      heap_valid; /* 0 off glibc, or before glibc 2.33 */
} CIRCLE_meminfo_t;

/**
 * Read this rank's resident set size and its high water mark, in bytes.
 *
 * Both come from /proc/self/status, so a platform that does not publish it
 * simply reports zeros rather than failing the run.
 */
static int CIRCLE_instr_meminfo(uint64_t* rss, uint64_t* hwm)
{
    *rss = 0;
    *hwm = 0;

    FILE* fp = fopen("/proc/self/status", "r");
    if(fp == NULL) {
        return 0;
    }

    char line[256];
    while(fgets(line, sizeof(line), fp) != NULL) {
        unsigned long long kb;

        if(sscanf(line, "VmRSS: %llu kB", &kb) == 1) {
            *rss = (uint64_t) kb * 1024;
        }
        else if(sscanf(line, "VmHWM: %llu kB", &kb) == 1) {
            *hwm = (uint64_t) kb * 1024;
        }
    }

    fclose(fp);

    return 1;
}

/**
 * Read the bytes this rank has allocated and not yet freed, split into what
 * came from the arena and what glibc took straight from mmap.
 */
static int CIRCLE_instr_heapinfo(uint64_t* heap, uint64_t* heap_mmap)
{
#ifdef CIRCLE_HAVE_MALLINFO2
    struct mallinfo2 mi = mallinfo2();
    *heap      = (uint64_t) mi.uordblks;
    *heap_mmap = (uint64_t) mi.hblkhd;
    return 1;
#else
    *heap      = 0;
    *heap_mmap = 0;
    return 0;
#endif
}

/**
 * Take both memory readings in one go.
 */
static void CIRCLE_instr_mem(CIRCLE_meminfo_t* m)
{
    m->rss_valid  = CIRCLE_instr_meminfo(&m->rss, &m->rss_hwm);
    m->heap_valid = CIRCLE_instr_heapinfo(&m->heap, &m->heap_mmap);

    return;
}

/*
 * Prometheus textfile output.
 *
 * Enabled by pointing CIRCLE_METRICS_DIR at a directory, normally the one
 * node_exporter's textfile collector reads.  Every rank writes its own file
 * there and rewrites it in place every CIRCLE_METRICS_INTERVAL seconds, so a
 * scrape always finds the rank's current state; the last write stays on disk
 * after the job ends, which is what makes a rank the kernel killed still
 * tell you how much memory it was holding when it died.
 *
 * Writes go to a dotfile first and are renamed into place, because the
 * collector reads the directory on its own schedule and a half-written file
 * would fail its parse.
 *
 * Everything the CIRCLEINSTR line reports is here, plus what is cheap to read
 * at sample time and has to be a series rather than a number at the end:
 * the queue's instantaneous size in items, in pool bytes and in bytes the
 * rank actually paid for, the bytes held by transfers still in flight, and
 * the sends outstanding behind them.  The lifetime peaks are kept as well,
 * since max_over_time() over a series can only see the samples it was given
 * and a rank can die between two of them.
 *
 * The derived fields of the CIRCLEINSTR line -- delta, rate, cbfrac -- are
 * deliberately absent.  rate() over the counters below recomputes all three,
 * and shipping a pre-averaged value would disagree with it at the edges of
 * an interval.
 */

/* how often to rewrite the file when CIRCLE_METRICS_INTERVAL says nothing
 * and CIRCLE_INSTRUMENT is not setting a cadence either */
#define CIRCLE_METRICS_DEFAULT_INTERVAL 60

#define CIRCLE_METRICS_PATH_MAX 4096

/* how a sample describes the rank that wrote it */
#define CIRCLE_METRICS_RUNNING 0  /* still in the work loop */
#define CIRCLE_METRICS_DONE    1  /* left the work loop normally */
#define CIRCLE_METRICS_ERROR   2  /* left through the MPI error handler */

static char CIRCLE_metrics_path[CIRCLE_METRICS_PATH_MAX];
static char CIRCLE_metrics_tmp[CIRCLE_METRICS_PATH_MAX];
static char CIRCLE_metrics_labels[1024];

/* counts CIRCLE_work_loop entries in this process, so that a program which
 * runs libcircle more than once -- a walk and then a copy, say -- does not
 * have its second pass overwrite the first pass's file, and so that the two
 * passes do not collide as duplicate label sets inside one scrape */
static int CIRCLE_metrics_invocation = 0;

/**
 * Copy src into dst keeping only characters that are safe in a filename and
 * in a Prometheus label value, replacing anything else with an underscore.
 * This is what keeps a job name out of the path, and quotes out of the file.
 */
static void CIRCLE_metrics_sanitize(const char* src, char* dst, size_t dstlen)
{
    size_t i = 0;

    if(dstlen == 0) {
        return;
    }

    for(; src[i] != '\0' && i + 1 < dstlen; i++) {
        char c = src[i];

        if((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') {
            dst[i] = c;
        }
        else {
            dst[i] = '_';
        }
    }

    dst[i] = '\0';

    return;
}

/**
 * Emit one metric family holding a single unsigned sample.
 */
static void CIRCLE_metric_u(FILE* fp, const char* name, const char* type,
                            const char* help, uint64_t value)
{
    fprintf(fp, "# HELP %s %s\n# TYPE %s %s\n%s{%s} %" PRIu64 "\n",
            name, help, name, type, name, CIRCLE_metrics_labels, value);

    return;
}

/**
 * Emit one metric family holding a single floating point sample.
 */
static void CIRCLE_metric_f(FILE* fp, const char* name, const char* type,
                            const char* help, double value)
{
    fprintf(fp, "# HELP %s %s\n# TYPE %s %s\n%s{%s} %.6f\n",
            name, help, name, type, name, CIRCLE_metrics_labels, value);

    return;
}

static void CIRCLE_metrics_write(CIRCLE_state_st* st, int status,
                                 const CIRCLE_meminfo_t* m);

/**
 * Work out whether a Prometheus textfile is wanted and where it goes.
 *
 * CIRCLE_METRICS_DIR alone is enough to turn the instrumentation on: it does
 * not need CIRCLE_INSTRUMENT, and it does not change what CIRCLE_INSTRUMENT
 * prints.  A directory we cannot write to disables the output with a warning
 * rather than failing the run, since a job should not die over its telemetry.
 */
static void CIRCLE_metrics_init(CIRCLE_state_st* st)
{
    st->metrics_enabled  = 0;
    st->metrics_interval = 0;
    st->metrics_keep     = 0;
    st->metrics_last     = MPI_Wtime();

    const char* dir = getenv("CIRCLE_METRICS_DIR");
    if(dir == NULL || dir[0] == '\0') {
        return;
    }

    /* how often to rewrite: an explicit interval wins, otherwise follow
     * whatever cadence CIRCLE_INSTRUMENT asked for, otherwise a minute.
     * Zero is legal and means write once, at the end of the run. */
    int secs = CIRCLE_METRICS_DEFAULT_INTERVAL;
    const char* ivstr = getenv("CIRCLE_METRICS_INTERVAL");

    if(ivstr != NULL && ivstr[0] != '\0') {
        secs = atoi(ivstr);

        if(secs < 0) {
            secs = 0;
        }
    }
    else if(st->instr_interval > 0) {
        secs = st->instr_interval;
    }

    /* A tag that separates one run's files, and one run's series, from the
     * next.  Without it two jobs sharing a node would write the same path,
     * and the collector unions the directory, so an overlap would also be a
     * duplicate label set and would fail the whole node's scrape.  The pid
     * fallback keeps that guarantee off a batch scheduler. */
    char job[64];
    const char* jobenv = getenv("CIRCLE_METRICS_JOB");

    if(jobenv == NULL || jobenv[0] == '\0') {
        jobenv = getenv("SLURM_JOB_ID");
    }

    if(jobenv != NULL && jobenv[0] != '\0') {
        CIRCLE_metrics_sanitize(jobenv, job, sizeof(job));
    }
    else {
        snprintf(job, sizeof(job), "pid%ld", (long) getpid());
    }

    char host[256];
    CIRCLE_metrics_sanitize(CIRCLE_instr_host, host, sizeof(host));

    CIRCLE_metrics_invocation++;

    int n = snprintf(CIRCLE_metrics_path, sizeof(CIRCLE_metrics_path),
                     "%s/circle_%s_%s_r%d_i%d.prom", dir, job, host,
                     st->rank, CIRCLE_metrics_invocation);

    if(n < 0 || (size_t) n >= sizeof(CIRCLE_metrics_path)) {
        LOG(CIRCLE_LOG_WARN,
            "CIRCLE_METRICS_DIR path is too long, metrics disabled.");
        return;
    }

    n = snprintf(CIRCLE_metrics_tmp, sizeof(CIRCLE_metrics_tmp),
                 "%s/.circle_%s_%s_r%d_i%d.prom.tmp", dir, job, host,
                 st->rank, CIRCLE_metrics_invocation);

    if(n < 0 || (size_t) n >= sizeof(CIRCLE_metrics_tmp)) {
        LOG(CIRCLE_LOG_WARN,
            "CIRCLE_METRICS_DIR path is too long, metrics disabled.");
        return;
    }

    /* Every sample in every file carries these, which is what keeps one
     * rank's series apart from another's inside the collector's union. */
    n = snprintf(CIRCLE_metrics_labels, sizeof(CIRCLE_metrics_labels),
                 "rank=\"%d\",host=\"%s\",jobid=\"%s\",invocation=\"%d\"",
                 st->rank, host, job, CIRCLE_metrics_invocation);

    if(n < 0 || (size_t) n >= sizeof(CIRCLE_metrics_labels)) {
        LOG(CIRCLE_LOG_WARN, "Metric labels are too long, metrics disabled.");
        return;
    }

    /* Whether to leave the file behind for a rank that finished cleanly.
     * Asking for nothing but the final sample and then deleting it would
     * leave nothing at all, so that combination keeps the file. */
    const char* keepstr = getenv("CIRCLE_METRICS_KEEP");
    int keep = (keepstr != NULL && keepstr[0] != '\0' && atoi(keepstr) != 0);

    if(secs == 0 && ! keep) {
        LOG(CIRCLE_LOG_INFO, "CIRCLE_METRICS_INTERVAL=0 writes only the final "
            "sample, so it is kept; set CIRCLE_METRICS_KEEP=0 with an interval "
            "to have the file removed instead.");
        keep = 1;
    }

    st->metrics_enabled  = 1;
    st->metrics_interval = secs;
    st->metrics_keep     = keep;

    LOG(CIRCLE_LOG_INFO, "Writing Prometheus metrics to %s every %d secs, "
        "%s on a clean exit.", CIRCLE_metrics_path, secs,
        keep ? "kept" : "removed");

    /* Take the first sample now rather than one interval from now.  It puts
     * the rank on the dashboard as soon as it starts, and more usefully it
     * finds a directory we cannot write while there is still someone
     * watching the job start, instead of a minute into a six hour walk. */
    CIRCLE_meminfo_t mem;
    CIRCLE_instr_mem(&mem);
    CIRCLE_metrics_write(st, CIRCLE_METRICS_RUNNING, &mem);
    st->metrics_last = MPI_Wtime();

    return;
}

/**
 * Write this rank's Prometheus textfile.
 *
 * Calls nothing in MPI, so the error handler can use it on the way out.
 */
static void CIRCLE_metrics_write(CIRCLE_state_st* st, int status,
                                 const CIRCLE_meminfo_t* m)
{
    if(! st->metrics_enabled) {
        return;
    }

    FILE* fp = fopen(CIRCLE_metrics_tmp, "w");

    if(fp == NULL) {
        LOG(CIRCLE_LOG_WARN, "Cannot write '%s' (errno=%d %s), disabling "
            "Prometheus metrics.", CIRCLE_metrics_tmp, errno, strerror(errno));
        st->metrics_enabled = 0;
        return;
    }

    CIRCLE_internal_queue_t* q = CIRCLE_INPUT_ST.queue;

    uint64_t q_items   = 0;
    uint64_t q_slots   = 0;
    uint64_t q_used    = 0;
    uint64_t q_pool    = 0;
    uint64_t q_offsets = 0;

    if(q != NULL) {
        q_items   = (uint64_t) q->count;
        q_slots   = (uint64_t) q->str_count;
        q_used    = (uint64_t) q->head;
        q_pool    = (uint64_t) q->bytes;
        q_offsets = (uint64_t) q->str_count * (uint64_t) sizeof(uintptr_t);
    }

    /* --- what the queue holds right now ------------------------------- */

    CIRCLE_metric_u(fp, "circle_queue_items", "gauge",
                    "Work items on this rank's queue.", q_items);
    CIRCLE_metric_u(fp, "circle_queue_slots", "gauge",
                    "Item slots allocated in the queue's offset array.",
                    q_slots);
    CIRCLE_metric_u(fp, "circle_queue_pool_used_bytes", "gauge",
                    "String pool bytes in use. Handing work to a peer drops "
                    "the item count without rewinding the pool, so this can "
                    "sit above what the item count implies.", q_used);
    CIRCLE_metric_u(fp, "circle_queue_pool_bytes", "gauge",
                    "String pool bytes allocated.", q_pool);
    CIRCLE_metric_u(fp, "circle_queue_offsets_bytes", "gauge",
                    "Bytes allocated to the queue's string offset array.",
                    q_offsets);
    CIRCLE_metric_u(fp, "circle_queue_alloc_bytes", "gauge",
                    "Total bytes the queue has allocated, pool plus offsets. "
                    "This is what the queue costs the rank.",
                    q_pool + q_offsets);

    /* --- the peaks, for the samples a scrape never saw ----------------- */

    if(q != NULL) {
        CIRCLE_metric_u(fp, "circle_queue_items_max", "gauge",
                        "Most work items held on the queue at once.",
                        (uint64_t) q->max_count);
        CIRCLE_metric_u(fp, "circle_queue_pool_used_bytes_max", "gauge",
                        "Most string pool bytes in use at once.",
                        (uint64_t) q->max_bytes);
        CIRCLE_metric_u(fp, "circle_queue_alloc_bytes_max", "gauge",
                        "Most bytes the queue has allocated at once.",
                        (uint64_t) q->max_alloc);
        CIRCLE_metric_u(fp, "circle_queue_item_bytes_max", "gauge",
                        "Longest single item ever pushed, including its nul.",
                        (uint64_t) q->item_bytes_max);

        /* --- how the queue got that big ------------------------------- */

        CIRCLE_metric_u(fp, "circle_queue_pushes_total", "counter",
                        "Items pushed by this rank's own callbacks. Work "
                        "arriving from a peer is counted by "
                        "circle_received_items_total instead.", q->pushes);
        CIRCLE_metric_u(fp, "circle_queue_pops_total", "counter",
                        "Items handed to this rank's process callback.",
                        q->pops);
        CIRCLE_metric_u(fp, "circle_queue_pool_extends_total", "counter",
                        "Times the string pool was reallocated larger. The "
                        "pool never shrinks, so these are why a rank's queue "
                        "allocation is what it is.", q->pool_extends);
        CIRCLE_metric_u(fp, "circle_queue_slot_extends_total", "counter",
                        "Times the string offset array was reallocated "
                        "larger.", q->slot_extends);
    }

    /* --- work transfer ------------------------------------------------- */

    CIRCLE_metric_u(fp, "circle_sendbuf_bytes", "gauge",
                    "Bytes held by work transfers still in flight. These are "
                    "copies, on top of the queue.",
                    (uint64_t) st->send_bytes);
    CIRCLE_metric_u(fp, "circle_sendbuf_bytes_max", "gauge",
                    "Most bytes held at once by transfers in flight.",
                    (uint64_t) st->instr_sendbuf_max);
    CIRCLE_metric_u(fp, "circle_sends_outstanding", "gauge",
                    "Work transfer sends that have not yet completed.",
                    (uint64_t) st->send_count);
    CIRCLE_metric_u(fp, "circle_shared_items_total", "counter",
                    "Work items handed to other ranks.",
                    st->instr_shared_items);
    CIRCLE_metric_u(fp, "circle_shared_transfers_total", "counter",
                    "Work transfers sent to other ranks.",
                    st->instr_shared_evt);
    CIRCLE_metric_u(fp, "circle_shared_transfer_items_max", "gauge",
                    "Largest single transfer this rank sent, in items.",
                    st->instr_shared_max);
    CIRCLE_metric_u(fp, "circle_received_items_total", "counter",
                    "Work items received from other ranks.",
                    st->instr_recv_items);
    CIRCLE_metric_u(fp, "circle_received_transfers_total", "counter",
                    "Work transfers received from other ranks.",
                    st->instr_recv_evt);

    /* --- demand this rank placed, and demand placed on it --------------- */

    CIRCLE_metric_u(fp, "circle_work_requests_total", "counter",
                    "Work requests this rank sent to peers.",
                    (uint64_t) st->local_work_requested);
    CIRCLE_metric_u(fp, "circle_no_work_replies_total", "counter",
                    "No-work replies this rank received.",
                    (uint64_t) st->local_no_work_received);
    CIRCLE_metric_u(fp, "circle_work_requests_received_total", "counter",
                    "Work requests peers sent to this rank.",
                    st->instr_req_recv);
    CIRCLE_metric_u(fp, "circle_no_work_replies_sent_total", "counter",
                    "No-work replies this rank sent back. Against "
                    "circle_work_requests_received_total, how often this rank "
                    "was a dead end for ranks trying to steal from it.",
                    st->instr_nowork_sent);
    CIRCLE_metric_u(fp, "circle_transfer_deferred_total", "counter",
                    "Times this rank refused to share work it had because it "
                    "already had too many sends in flight.",
                    st->instr_backlog_defer);
    CIRCLE_metric_u(fp, "circle_work_request_outstanding", "gauge",
                    "1 while this rank is waiting on a reply to its own work "
                    "request.", (uint64_t)(st->work_requested ? 1 : 0));

    /* --- where this rank's time went ------------------------------------ */

    CIRCLE_metric_u(fp, "circle_items_processed_total", "counter",
                    "Work items this rank completed.",
                    (uint64_t)(st->local_objects_processed > 0 ?
                               st->local_objects_processed : 0));
    CIRCLE_metric_f(fp, "circle_callback_seconds_total", "counter",
                    "Seconds spent inside the process callback. A rank is "
                    "deaf to steal requests while it is in there, so "
                    "rate() of this is the fraction of time it could not "
                    "share work.", st->instr_cb_total);
    CIRCLE_metric_f(fp, "circle_idle_seconds_total", "counter",
                    "Seconds spent in work loop iterations with an empty "
                    "queue, i.e. starved and looking for work.",
                    st->instr_idle_total);
    CIRCLE_metric_u(fp, "circle_loop_iterations_total", "counter",
                    "Work loop iterations.", st->instr_loops);

    /* --- what the whole rank costs -------------------------------------- */

    if(m->rss_valid) {
        CIRCLE_metric_u(fp, "circle_rss_bytes", "gauge",
                        "Resident set size of this rank's process.", m->rss);
        CIRCLE_metric_u(fp, "circle_rss_hwm_bytes", "gauge",
                        "Peak resident set size of this rank's process.",
                        m->rss_hwm);
    }

    if(m->heap_valid) {
        CIRCLE_metric_u(fp, "circle_heap_bytes", "gauge",
                        "Bytes allocated and not yet freed. Resident size far "
                        "above heap plus heap_mmap is memory nothing in this "
                        "process allocated: MPI, mapped files, the kernel.",
                        m->heap);
        CIRCLE_metric_u(fp, "circle_heap_mmap_bytes", "gauge",
                        "Bytes glibc took straight from mmap for large "
                        "blocks.", m->heap_mmap);
    }

    /* --- is this still live? --------------------------------------------- */

    CIRCLE_metric_u(fp, "circle_ranks", "gauge",
                    "Ranks in this libcircle job.", (uint64_t) st->size);
    CIRCLE_metric_u(fp, "circle_rank_active", "gauge",
                    "1 while this rank is in the work loop, 0 once it has "
                    "left it. A file whose value stays 1 after the job ended "
                    "is a rank that died without getting to say so, which is "
                    "what an OOM kill looks like from here.",
                    (uint64_t)(status == CIRCLE_METRICS_RUNNING ? 1 : 0));
    CIRCLE_metric_u(fp, "circle_rank_error", "gauge",
                    "1 if this rank left through the MPI error handler.",
                    (uint64_t)(status == CIRCLE_METRICS_ERROR ? 1 : 0));
    CIRCLE_metric_u(fp, "circle_abort_active", "gauge",
                    "1 if this rank has seen an abort.",
                    (uint64_t)(CIRCLE_ABORT_FLAG ? 1 : 0));
    CIRCLE_metric_f(fp, "circle_sample_timestamp_seconds", "gauge",
                    "Unix time this file was written.",
                    (double) time(NULL));

    if(fclose(fp) != 0) {
        LOG(CIRCLE_LOG_WARN, "Failed to write '%s' (errno=%d %s), disabling "
            "Prometheus metrics.", CIRCLE_metrics_tmp, errno, strerror(errno));
        unlink(CIRCLE_metrics_tmp);
        st->metrics_enabled = 0;
        return;
    }

    /* the collector reads the directory on its own schedule, so the file
     * has to appear whole or not at all */
    if(rename(CIRCLE_metrics_tmp, CIRCLE_metrics_path) != 0) {
        LOG(CIRCLE_LOG_WARN, "Failed to rename '%s' to '%s' (errno=%d %s), "
            "disabling Prometheus metrics.", CIRCLE_metrics_tmp,
            CIRCLE_metrics_path, errno, strerror(errno));
        unlink(CIRCLE_metrics_tmp);
        st->metrics_enabled = 0;
    }

    return;
}

/**
 * Remove this rank's file on the way out of a clean run.
 *
 * A process that put a file in a shared directory is the thing that should
 * take it away again.  Nothing downstream will do it for us: the textfile
 * collector re-reads the directory on every scrape and re-exports whatever it
 * finds with the time of that scrape, not the time the file was written, so a
 * file left behind does not go stale and fade out -- a finished rank's queue
 * depth is reported as the current queue depth, at every scrape, forever.
 * (node_exporter does publish each file's mtime separately, as
 * node_textfile_mtime_seconds, but only a query written to join against it
 * would notice, and no dashboard does that by default.)
 *
 * Deleting costs nothing that was already scraped: Prometheus keeps those
 * samples under its own retention, and this file is only the surface they
 * were read from.  What it costs is the window between the last scrape and
 * the exit -- and the lifetime peaks, which are the part of a final sample
 * worth having, are monotonic, so an earlier scrape already holds a close
 * lower bound, and the CIRCLEINSTR FINAL line holds them exactly.
 *
 * CIRCLE_METRICS_KEEP=1 is for a consumer that is not node_exporter: one that
 * reads the directory once, or archives it, and does its own cleanup.
 *
 * Only a clean exit removes anything.  A rank that failed keeps its file, so
 * that a file still present once a job is over means something went wrong
 * with the rank that wrote it.
 */
static void CIRCLE_metrics_remove(CIRCLE_state_st* st)
{
    if(! st->metrics_enabled) {
        return;
    }

    if(unlink(CIRCLE_metrics_path) != 0 && errno != ENOENT) {
        LOG(CIRCLE_LOG_WARN, "Failed to remove '%s' (errno=%d %s); it will be "
            "exported as current state until something else removes it.",
            CIRCLE_metrics_path, errno, strerror(errno));
    }

    return;
}

/**
 * Write a last sample from a path that is about to exit().
 *
 * A rank the kernel kills outright says nothing, and the periodic file
 * already on disk is the whole reason this is worth writing at all.  But a
 * rank that dies through the MPI error handler still has time to mark
 * itself down, which is the difference between a dashboard showing a dead
 * rank and showing a stuck one.  Calls nothing in MPI, since MPI is what
 * failed.
 */
static void CIRCLE_instr_flush(void)
{
    CIRCLE_state_st* st = CIRCLE_instr_state;

    if(st == NULL || ! st->metrics_enabled) {
        return;
    }

    CIRCLE_meminfo_t mem;
    CIRCLE_instr_mem(&mem);

    CIRCLE_metrics_write(st, CIRCLE_METRICS_ERROR, &mem);

    return;
}

/**
 * Per-iteration bookkeeping: count the spin and stamp when it started, so
 * that the sample below and the idle accounting share one clock reading.
 */
static void CIRCLE_instr_tick(CIRCLE_state_st* st)
{
    if(st->instr_enabled) {
        st->instr_loops++;
        st->instr_now = MPI_Wtime();
    }

    return;
}

static void CIRCLE_instr_emit(CIRCLE_state_st* st, int final)
{
    if(! st->instr_enabled) {
        return;
    }

    double now = st->instr_now;

    /* the two sinks keep their own cadence, so that a 10 second log and a
     * 60 second scrape do not have to agree */
    int do_stdout = st->instr_stdout &&
                    (final || (now - st->instr_last) >= (double) st->instr_interval);

    int do_prom = st->metrics_enabled &&
                  (final || (st->metrics_interval > 0 &&
                             (now - st->metrics_last) >= (double) st->metrics_interval));

    if(! do_stdout && ! do_prom) {
        return;
    }

    CIRCLE_meminfo_t mem;
    CIRCLE_instr_mem(&mem);

    if(do_stdout) {
        uint32_t qdepth = CIRCLE_INPUT_ST.queue->count;
        int32_t  delta  = st->local_objects_processed - st->instr_proc_last;
        double   dt     = now - st->instr_last;
        double   rate   = (dt > 0.0) ? (double) delta / dt : 0.0;
        double   cbfrac = (dt > 0.0) ? (st->instr_t_in_cb / dt) : 0.0;

        char ts[32];
        time_t lt = time(NULL);
        strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%S", localtime(&lt));

        fprintf(stdout,
                "[%s] [CIRCLEINSTR]%s rank=%d host=%s qdepth=%" PRIu32
                " processed=%" PRId32 " delta=%" PRId32 " rate=%.0f/s"
                " req=%" PRIu32 " nowork=%" PRIu32
                " shared_items=%" PRIu64 " shared_evt=%" PRIu64 " shared_max=%" PRIu64
                " recv_items=%" PRIu64 " recv_evt=%" PRIu64 " cbfrac=%.2f"
                " qmax_items=%" PRId32 " qmax_bytes=%" PRIu64
                " qmax_alloc=%" PRIu64 " sendbuf_max=%" PRIu64
                " rss=%" PRIu64 " rss_hwm=%" PRIu64
                " heap=%" PRIu64 " heap_mmap=%" PRIu64 "\n",
                ts, final ? " FINAL" : "", st->rank, CIRCLE_instr_host, qdepth,
                st->local_objects_processed, delta, rate,
                st->local_work_requested, st->local_no_work_received,
                st->instr_shared_items, st->instr_shared_evt, st->instr_shared_max,
                st->instr_recv_items, st->instr_recv_evt, cbfrac,
                CIRCLE_INPUT_ST.queue->max_count,
                (uint64_t) CIRCLE_INPUT_ST.queue->max_bytes,
                (uint64_t) CIRCLE_INPUT_ST.queue->max_alloc,
                (uint64_t) st->instr_sendbuf_max,
                mem.rss, mem.rss_hwm, mem.heap, mem.heap_mmap);
        fflush(stdout);

        /* start a fresh interval; shared and recv counters stay cumulative */
        st->instr_last = now;
        st->instr_proc_last = st->local_objects_processed;
        st->instr_t_in_cb = 0.0;
    }

    if(do_prom) {
        if(final && ! st->metrics_keep) {
            /* this rank finished, so take its file away rather than leave a
             * finished job being exported as a running one */
            CIRCLE_metrics_remove(st);
        }
        else {
            CIRCLE_metrics_write(st,
                                 final ? CIRCLE_METRICS_DONE : CIRCLE_METRICS_RUNNING,
                                 &mem);
        }

        st->metrics_last = now;
    }

    return;
}

/**
 * Turn the instrumentation on if either sink asked for it.
 *
 * CIRCLE_INSTRUMENT=<secs> asks for the CIRCLEINSTR line on stdout.
 * CIRCLE_METRICS_DIR=<path> asks for a Prometheus textfile per rank.
 * Either one on its own is enough; the counters themselves cost nothing
 * when neither is set, which is what instr_enabled gates.
 */
static void CIRCLE_instr_init(CIRCLE_state_st* st)
{
    const char* envstr = getenv("CIRCLE_INSTRUMENT");
    int secs = (envstr != NULL) ? atoi(envstr) : 0;

    st->instr_stdout        = (secs > 0);
    st->instr_interval      = (secs > 0) ? secs : 0;
    st->instr_last          = MPI_Wtime();
    st->instr_now           = st->instr_last;
    st->instr_t_in_cb       = 0.0;
    st->instr_cb_total      = 0.0;
    st->instr_idle_total    = 0.0;
    st->instr_loops         = 0;
    st->instr_proc_last     = st->local_objects_processed;
    st->instr_shared_items  = 0;
    st->instr_shared_evt    = 0;
    st->instr_shared_max    = 0;
    st->instr_recv_items    = 0;
    st->instr_recv_evt      = 0;
    st->instr_req_recv      = 0;
    st->instr_nowork_sent   = 0;
    st->instr_backlog_defer = 0;
    st->instr_sendbuf_max   = 0;

    if(gethostname(CIRCLE_instr_host, sizeof(CIRCLE_instr_host)) != 0) {
        CIRCLE_instr_host[0] = '\0';
    }

    CIRCLE_instr_host[sizeof(CIRCLE_instr_host) - 1] = '\0';

    /* needs instr_interval above, which it falls back to for its cadence */
    CIRCLE_metrics_init(st);

    st->instr_enabled = (st->instr_stdout || st->metrics_enabled);

    /* let the MPI error handler flush a last sample on its way out */
    CIRCLE_instr_state = st->instr_enabled ? st : NULL;

    return;
}

static void CIRCLE_work_loop(CIRCLE_state_st* sptr, CIRCLE_handle* q_handle)
{
    int cleanup = 0;

    /* initialize instrumentation; a no-op unless CIRCLE_INSTRUMENT or
     * CIRCLE_METRICS_DIR asked for it */
    CIRCLE_instr_init(sptr);

    /* Loop until done, we break on normal termination or abort */
    while(1) {
        /* stamp this iteration, then emit a periodic instrumentation
         * sample (both no-ops unless enabled); placed here so idle ranks
         * report too, not just busy ones */
        CIRCLE_instr_tick(sptr);
        CIRCLE_instr_emit(sptr, 0);

        /* Check for and service work requests */
        CIRCLE_workreq_check(CIRCLE_INPUT_ST.queue, sptr, cleanup);

        /* process any incoming work receipt messages */
        CIRCLE_workreceipt_check(CIRCLE_INPUT_ST.queue, sptr);

        /* release buffers of any sends that have completed */
        CIRCLE_worksend_check(sptr);

        /* check for incoming abort messages */
        CIRCLE_abort_check(sptr, cleanup);

        /* Make progress on any outstanding reduction */
        if(sptr->reduce_enabled) {
            CIRCLE_reduce_check(sptr, sptr->local_objects_processed, cleanup);
        }

        /* If I have no work, request work from another rank */
        if(CIRCLE_INPUT_ST.queue->count == 0) {
            CIRCLE_request_work(CIRCLE_INPUT_ST.queue, sptr, cleanup);
        }

        /* If I have some work and have not received a signal to
         * abort, process one work item */
        if(CIRCLE_INPUT_ST.queue->count > 0 && !CIRCLE_ABORT_FLAG) {
            if(sptr->instr_enabled) {
                /* time the process callback so we can see how much of the
                 * interval a rank spends doing work vs. able to share it.
                 * The per-interval figure is what the log line reports; the
                 * running total is what Prometheus takes a rate() of */
                double cb_start = MPI_Wtime();
                (*(CIRCLE_INPUT_ST.process_cb))(q_handle);
                double cb_secs = MPI_Wtime() - cb_start;
                sptr->instr_t_in_cb  += cb_secs;
                sptr->instr_cb_total += cb_secs;
            }
            else {
                (*(CIRCLE_INPUT_ST.process_cb))(q_handle);
            }
            sptr->local_objects_processed++;
        }
        /* If I don't have work, or if I received signal to abort,
         * check for termination */
        else {
            /* check whether we have terminated */
            int term_status;
            if (sptr->term_tree_enabled) {
                term_status = CIRCLE_check_for_term_allreduce(sptr);
            }
            else {
                term_status = CIRCLE_check_for_term(sptr);
            }

            /* this iteration found nothing to do, so charge its whole
             * cost to being starved rather than to doing work */
            if(sptr->instr_enabled) {
                sptr->instr_idle_total += MPI_Wtime() - sptr->instr_now;
            }

            if(term_status == TERMINATE) {
                /* got the terminate signal, break the loop */
                LOG(CIRCLE_LOG_DBG, "Received termination signal.");
                /* emit final per-rank totals before we leave the loop */
                CIRCLE_instr_emit(sptr, 1);
                break;
            }
        }
    }

    /* We get here either because all procs have completed all work,
     * or we got an ABORT message. */

    /* We need to be sure that all sent messages have been received
     * before returning control to the user, so that if the caller
     * invokes libcirlce again, no messages from this invocation
     * interfere with messages from the next.  Since receivers do not
     * know wether a message is coming to them, a sender records whether
     * it has a message outstanding.  When a receiver gets a message,
     * it acknowledges receipt by sending a reply back to the sender,
     * and at that point, the sender knows its message is no longer
     * outstanding.  All processes continue to receive and reply to
     * incoming messages until all senders have declared that they
     * have no more outstanding messages. */

    /* To get here when using the termination allreduce, we can be sure
     * that there is both no outstanding work transfer message for this
     * process nor any additional termination allreduce messages to
     * cleanup.  This was not immediately obvious, so here is a proof
     * to convince myself:
     *
     * Assumptions (requirements):
     * a) A process only makes progress on the current termination
     *    reduction when its queue is empty or it is in abort state.
     * b) If a process is in abort state, it does not transfer work.
     * c) If a process transferred work at any point before sending
     *    to its parent, it will force a new reduction iteration after
     *    the work has been transferred to the new process by setting
     *    its reduction flag to 0.
     *
     * Question:
     * - Can a process have an outstanding work transfer at the point
     *   it receives 1 from the termination allreduce?
     *
     * Answer: No (why?)
     * In order to send to its parent, this process (X) must have an
     * empty queue or is in the abort state.  If it transferred data
     * before calling the reduction, it would set its flag=0 and
     * force a new reduction iteration.  So to get a 1 from the
     * reduction it must not have transferred data before sending to
     * its parent.  If the process was is abort state, it cannot have
     * transferred work after sending to its parent, so it can only be
     * that its queue must have been empty, then it sent flag=1 to its
     * parent, and then transferred work.
     *
     * For its queue to have been empty and then for it to have
     * transferred work later, it must have received work items from
     * another process (Y).  If that sending process (Y) was from a
     * process yet to contribute its flag to the allreduce, the current
     * iteration would return 0, so it must be from a process that had
     * already contributed a 1.  For that process (Y) to have sent 1 to
     * its own parent, it must have an empty queue or be in the abort
     * state.  If it was in abort state, it could not have transferred
     * work, so it must have had an empty queue, meaning that it must
     * have acquired the work items from another process (Z) and
     * process Z cannot be either process X or Y.
     *
     * We can apply this logic recursively until we rule out all
     * processes in the tree, i.e., no process yet to send to its
     * parent and no process that has already sent a 1 to its parent,
     * and of course if any process had sent 0 to its parent, then
     * the allreduce will not return 1 on that iteration.
     *
     * Thus, there is no need to cleanup work transfer or termination
     * allreduce messages at this point. */

    cleanup = 1;

    /* clear up any MPI messages that may still be outstanding */
    while(1) {
        /* start a non-blocking barrier once we have no outstanding
         * items, this includes any non-blocking send we posted, since
         * its buffer is not ours to free until the send completes and
         * a stray message would confuse the next invocation */
        if(! sptr->work_requested     &&
           ! sptr->reduce_outstanding &&
           ! sptr->abort_outstanding  &&
           sptr->send_count == 0      &&
           sptr->work_request_req == MPI_REQUEST_NULL &&
           sptr->token_send_req == MPI_REQUEST_NULL)
        {
            CIRCLE_barrier_start(sptr);
        }

        /* break the loop when the non-blocking barrier completes */
        if(CIRCLE_barrier_test(sptr)) {
            break;
        }

        /* send no work message for any work request that comes in */
        CIRCLE_workreq_check(CIRCLE_INPUT_ST.queue, sptr, cleanup);

        /* release buffers of any sends that have completed */
        CIRCLE_worksend_check(sptr);

        /* cleanup any outstanding reduction */
        if(sptr->reduce_enabled) {
            CIRCLE_reduce_check(sptr, sptr->local_objects_processed, cleanup);
        }

        /* receive any incoming work reply messages */
        CIRCLE_request_work(CIRCLE_INPUT_ST.queue, sptr, cleanup);

        /* drain any outstanding abort messages */
        CIRCLE_abort_check(sptr, cleanup);

        /* if we're using circle-based token passing, drain any
         * messages still outstanding */
        if(! sptr->term_tree_enabled) {
            /* check for and receive any incoming token */
            CIRCLE_token_check(sptr);

            /* if we have an outstanding token, check whether it's been received */
            if(sptr->token_send_req != MPI_REQUEST_NULL) {
                int flag;
                MPI_Status status;
                MPI_Test(&sptr->token_send_req, &flag, &status);
            }
        }
    }

    /* The barrier has completed, so every process has received
     * everything we sent it.  Collect our sends and release their
     * buffers before we go any further. */
    CIRCLE_worksend_wait(sptr);

    /* execute final, synchronous reduction if enabled, this ensures
     * that we fire at least one reduce and one with the final result */
    if(sptr->reduce_enabled) {
        CIRCLE_reduce_sync(sptr, sptr->local_objects_processed);
    }

    /* if any process is in the abort state,
     * set all to be in the abort state */
    CIRCLE_abort_reduce(sptr);

    return;
}

/**
 * @brief Sets up libcircle, calls work loop function
 *
 * - Main worker function. This function:
 *     -# Initializes MPI
 *     -# Initializes internal libcircle data structures
 *     -# Calls libcircle's main work loop function.
 *     -# Checkpoints if CIRCLE_abort has been called by a rank.
 */
int8_t CIRCLE_worker()
{
    /* Holds all worker state */
    CIRCLE_state_st local_state;
    CIRCLE_state_st* sptr = &local_state;

    /* Provides an interface to the queue. */
    queue_handle.enqueue = &CIRCLE_enqueue;
    queue_handle.dequeue = &CIRCLE_dequeue;
    queue_handle.local_queue_size = &CIRCLE_local_queue_size;

    /* get MPI communicator */
    MPI_Comm comm = CIRCLE_INPUT_ST.comm;

    /* get our rank and the size of the communicator */
    int rank, size;
    MPI_Comm_rank(comm, &rank);
    MPI_Comm_size(comm, &size);

    /* initialize all local state variables */
    CIRCLE_init_local_state(comm, sptr);

    /* setup an MPI error handler */
    MPI_Errhandler circle_err;
    MPI_Comm_create_errhandler(CIRCLE_MPI_error_handler, &circle_err);
    MPI_Comm_set_errhandler(comm, circle_err);

    /* print settings of some runtime tunables */
    if(CIRCLE_INPUT_ST.options & CIRCLE_SPLIT_EQUAL) {
        LOG(CIRCLE_LOG_DBG, "Using equalized load splitting.");
    }

    if(CIRCLE_INPUT_ST.options & CIRCLE_SPLIT_RANDOM) {
        LOG(CIRCLE_LOG_DBG, "Using randomized load splitting.");
    }

    if(CIRCLE_INPUT_ST.options & CIRCLE_CREATE_GLOBAL) {
        LOG(CIRCLE_LOG_DBG, "Create callback enabled on all ranks.");
    }
    else {
        LOG(CIRCLE_LOG_DBG, "Create callback enabled on rank 0 only.");
    }

    if(CIRCLE_INPUT_ST.options & CIRCLE_TERM_TREE) {
        LOG(CIRCLE_LOG_DBG, "Using tree termination detection.");
    }
    else {
        LOG(CIRCLE_LOG_DBG, "Using circle termination detection.");
    }

    LOG(CIRCLE_LOG_DBG, "Tree width: %d", CIRCLE_INPUT_ST.tree_width);
    LOG(CIRCLE_LOG_DBG, "Reduce period (secs): %d", CIRCLE_INPUT_ST.reduce_period);

    /**********************************
     * this is where the heavy lifting is done
     **********************************/

    /* add initial work to queues by calling create_cb,
     * only invoke on master unless CREATE_GLOBAL is set */
    if(rank == 0 || CIRCLE_INPUT_ST.options & CIRCLE_CREATE_GLOBAL) {
        (*(CIRCLE_INPUT_ST.create_cb))(&queue_handle);
    }

    /* work until we get a terminate message */
    CIRCLE_work_loop(sptr, &queue_handle);

    /* we may have dropped out early from an abort signal,
     * in which case we should checkpoint here */
    if(CIRCLE_ABORT_FLAG) {
        CIRCLE_checkpoint();
    }

    /**********************************
     * end work
     **********************************/

    /* optionally print summary info */
    if (CIRCLE_debug_level >= CIRCLE_LOG_INFO) {
        /* allocate memory for summary data */
        size_t array_elems = (size_t) size;
        uint32_t* total_objects_processed_array = (uint32_t*) calloc(array_elems, sizeof(uint32_t));
        uint32_t* total_work_requests_array = (uint32_t*) calloc(array_elems, sizeof(uint32_t));
        uint32_t* total_no_work_received_array = (uint32_t*) calloc(array_elems, sizeof(uint32_t));

        /* gather and reduce summary info */
        MPI_Gather(&sptr->local_objects_processed,    1, MPI_INT,
                   &total_objects_processed_array[0], 1, MPI_INT,
                   0, comm);
        MPI_Gather(&sptr->local_work_requested,   1, MPI_INT,
                   &total_work_requests_array[0], 1, MPI_INT,
                   0, comm);
        MPI_Gather(&sptr->local_no_work_received,    1, MPI_INT,
                   &total_no_work_received_array[0], 1, MPI_INT,
                   0, comm);

        int total_objects_processed = 0;
        MPI_Reduce(&sptr->local_objects_processed, &total_objects_processed, 1,
                   MPI_INT, MPI_SUM, 0, comm);

        /* print summary from rank 0 */
        if(rank == 0) {
            int i;
            for(i = 0; i < size; i++) {
                LOG(CIRCLE_LOG_INFO, "Rank %d\tObjects Processed %d\t%0.3lf%%", i,
                    total_objects_processed_array[i],
                    (double)total_objects_processed_array[i] /
                    (double)total_objects_processed * 100.0);
                LOG(CIRCLE_LOG_INFO, "Rank %d\tWork requests: %d", i, total_work_requests_array[i]);
                LOG(CIRCLE_LOG_INFO, "Rank %d\tNo work replies: %d", i, total_no_work_received_array[i]);
            }

            LOG(CIRCLE_LOG_INFO,
                "Total Objects Processed: %d", total_objects_processed);
        }

        /* free memory */
        CIRCLE_free(&total_no_work_received_array);
        CIRCLE_free(&total_work_requests_array);
        CIRCLE_free(&total_objects_processed_array);
    }

    /* restore original error handler and free our custom one */
    MPI_Comm_set_errhandler(comm, MPI_ERRORS_ARE_FATAL);
    MPI_Errhandler_free(&circle_err);

    /* Our handler is no longer installed, so nothing can reach the state
     * through this pointer again; drop it before the state it names goes
     * out of scope with this frame.  Clearing it here rather than when the
     * work loop ends is deliberate: an MPI error during the cleanup and
     * reduce phases above still finds a live state and still gets to mark
     * the rank down, instead of leaving it to read as one that vanished. */
    CIRCLE_instr_state = NULL;

    /* free memory */
    CIRCLE_finalize_local_state(sptr);

    return 0;
}

/* EOF */
