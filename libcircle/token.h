#ifndef TOKEN_H
#define TOKEN_H

#include <getopt.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <mpi.h>

#include "queue.h"
#include "lib.h"

enum tags {
    WHITE,
    BLACK,
    TERMINATE = -1,
    CIRCLE_TAG_WORK_REQUEST,
    CIRCLE_TAG_WORK_REPLY,
    CIRCLE_TAG_WORK_RECEIPT,
    CIRCLE_TAG_TOKEN,
    CIRCLE_TAG_REDUCE,
    CIRCLE_TAG_BARRIER,
    CIRCLE_TAG_TERM,
    CIRCLE_TAG_ABORT_REQUEST,
    CIRCLE_TAG_ABORT_REPLY,
    CIRCLE_TAG_ABORT_REDUCE,
    MSG_VALID,
    MSG_INVALID,
    PAYLOAD_ABORT = -32
};

typedef struct options {
    char* beginning_path;
    int  verbose;
} options;

/* records info about the tree of spawn processes */
typedef struct CIRCLE_tree_state_st {
    int rank;         /* our global rank (0 to ranks-1) */
    int ranks;        /* number of nodes in tree */
    int parent_rank;  /* rank of parent */
    int children;     /* number of children we have */
    int* child_ranks; /* global ranks of our children */
} CIRCLE_tree_state_st;

typedef struct CIRCLE_state_st {
    /* communicator and our rank and its size */
    MPI_Comm comm;
    int rank;
    int size;

    /* tracks state of token */
    int token_is_local;          /* flag indicating whether we have the token */
    int token_proc;              /* current color of process: WHITE, BLACK, TERMINATE */
    int token_buf;               /* buffer holding current token color */
    int token_src;               /* rank of process who will send token to us */
    int token_dest;              /* rank of process to which we send token */
    MPI_Request token_send_req;  /* request associated with pending receive */

    /* offset arrays are used to transfer length of items while sending work */
    int offsets_count;     /* number of offsets in work offset array */
    int* offsets_recv_buf; /* buffer in which to receive an array of offsets when receiving work */

    /* these are used for persistent receives of work request messages
     * from other tasks */
    int* requestors; /* list of ranks requesting work from us */

    /* used to randomly pick next process to requeset work from */
    unsigned seed;      /* seed for random number generator */
    int next_processor; /* rank of next process to request work from */

    /* manage state for requesting work from other procs */
    int work_requested;             /* flag indicating we have requested work */
    int work_requested_rank;        /* rank of process we requested work from */
    MPI_Request work_request_req;   /* request for our outstanding work request message */

    /* we never block in a send on the work transfer path, since a process
     * that is blocked in a send stops servicing incoming messages, which
     * stalls every other process that is waiting on it.  instead we post
     * non-blocking sends and hold on to the request and its buffer until
     * the send completes */
    int send_count;         /* number of outstanding sends */
    int send_capacity;      /* allocated length of arrays below */
    MPI_Request* send_reqs; /* request for each outstanding send */
    void** send_bufs;       /* buffer backing each outstanding send, may be NULL */
    size_t* send_sizes;     /* bytes of the buffer backing each outstanding send */
    size_t send_bytes;      /* bytes currently held by outstanding send buffers */

    /* tree used for collective operations */
    CIRCLE_tree_state_st tree;   /* parent and children of tree */

    /* manage state for reduction operations */
    int reduce_enabled;          /* flag indicating whether reductions are enabled */
    double reduce_time_last;     /* time at which last reduce ran */
    double reduce_time_interval; /* seconds between reductions */
    int reduce_outstanding;      /* flag indicating whether a reduce is outstanding */
    int reduce_replies;          /* keeps count of number of children who have replied */
    long long int reduce_buf[3]; /* local reduction buffer */

    /* manage state for barrier operations */
    int barrier_started; /* flag indicating whether local process has initiated barrier */
    int barrier_up;      /* flag indicating whether we have sent message to parent */
    int barrier_replies; /* keeps count of number of chidren who have replied */

    /* manage state for termination allreduce operations */
    int term_tree_enabled; /* flag indicating whether to use tree-based termination */
    int work_outstanding;  /* counter to track number of outstanding work transfer messages */
    int term_flag;    /* whether we have sent work to anyone since last allreduce */
    int term_up;      /* flag indicating whether we have sent message to parent */
    int term_replies; /* keeps count of number of chidren who have replied */

    /* manage state for abort broadcast tree */
    int abort_state;        /* flag tracking whether process is in abort state or not */
    int abort_outstanding;  /* flag indicating whether we are waiting on abort reply messages */
    int abort_num_req;      /* number of abort requests */
    MPI_Request* abort_req; /* pointer to array of MPI_Requests for abort messages */

    /* profiling counters */
    int32_t local_objects_processed; /* number of locally completed work items */
    uint32_t local_work_requested;   /* number of work requests we have sent to others */
    uint32_t local_no_work_received; /* number of "no work" replies we have received */

    /* work-distribution instrumentation.  Two independent sinks ask for it:
     * the human-readable CIRCLEINSTR line on stdout (CIRCLE_INSTRUMENT=<secs>)
     * and the Prometheus textfile (CIRCLE_METRICS_DIR=<path>).  instr_enabled
     * is the single gate on the accounting itself: when it is 0 nothing is
     * timed and no counter below is maintained. */
    int      instr_enabled;      /* 1 if either sink wants the counters */
    int      instr_stdout;       /* 1 if the CIRCLEINSTR line is wanted */
    int      instr_interval;     /* stdout sample interval in seconds */
    double   instr_last;         /* MPI_Wtime of last emitted stdout sample */
    double   instr_t_in_cb;      /* seconds in process callback this interval */
    double   instr_cb_total;     /* lifetime seconds in process callback; never
                                  * reset, so Prometheus can rate() it */
    int32_t  instr_proc_last;    /* local_objects_processed at last sample */
    double   instr_now;          /* MPI_Wtime at the top of this loop iteration */
    uint64_t instr_loops;        /* work loop iterations; with the two times
                                  * above this separates working from spinning */
    double   instr_idle_total;   /* lifetime seconds in iterations with nothing
                                  * to process, i.e. starved waiting for work */
    uint64_t instr_shared_items; /* total work items handed to other ranks */
    uint64_t instr_shared_evt;   /* number of transfers we sent (count > 0) */
    uint64_t instr_shared_max;   /* largest single transfer we sent */
    uint64_t instr_recv_items;   /* total work items received from other ranks */
    uint64_t instr_recv_evt;     /* number of transfers we received (count > 0) */
    uint64_t instr_req_recv;     /* work requests peers sent us */
    uint64_t instr_nowork_sent;  /* "no work" replies we sent back */
    uint64_t instr_backlog_defer;/* times we turned requestors away because we
                                  * already had too many sends in flight */
    size_t   instr_sendbuf_max;  /* most bytes held at once by in-flight sends */

    /* Prometheus textfile output, enabled by CIRCLE_METRICS_DIR */
    int      metrics_enabled;    /* 1 if a .prom file is being written */
    int      metrics_interval;   /* seconds between writes; 0 means final only */
    int      metrics_keep;       /* 1 to leave the file behind on a clean exit */
    double   metrics_last;       /* MPI_Wtime of last .prom write */
} CIRCLE_state_st;

/* given the rank of the calling process, the number of ranks in the job,
 * and a degree k, compute parent and children of tree rooted at rank 0
 * and store in tree structure */
void CIRCLE_tree_init(int32_t rank, int32_t ranks, int32_t k, MPI_Comm comm, CIRCLE_tree_state_st* t);

/* free resources allocated in CIRCLE_tree_init */
void CIRCLE_tree_free(CIRCLE_tree_state_st* t);

/* initiate and execute reduction in background */
void CIRCLE_reduce_check(CIRCLE_state_st* st, int count, int cleanup);

/* execute synchronous reduction */
void CIRCLE_reduce_sync(CIRCLE_state_st* st, int count);

/* start non-blocking barrier */
void CIRCLE_barrier_start(CIRCLE_state_st* st);

/* test for completion of non-blocking barrier,
 * returns 1 when all procs have called barrier_start (and resets),
 * returns 0 otherwise */
int CIRCLE_barrier_test(CIRCLE_state_st* st);

/* test for abort, forward abort messages on tree if needed,
 * draining incoming abort messages */
void CIRCLE_abort_check(CIRCLE_state_st* st, int cleanup);

/* execute an allreduce to determine whether any rank has entered
 *  * the abort state, and if so, set all ranks to be in abort state */
void CIRCLE_abort_reduce(CIRCLE_state_st* st);

void CIRCLE_get_next_proc(CIRCLE_state_st* st);

/* checks for and receives an incoming token message,
 * then updates state */
void CIRCLE_token_check(CIRCLE_state_st* st);

int  CIRCLE_check_for_term(CIRCLE_state_st* st);

int  CIRCLE_check_for_term_allreduce(CIRCLE_state_st* st);

void CIRCLE_workreceipt_check(CIRCLE_internal_queue_t* queue,
                          CIRCLE_state_st* state);

/* reap any non-blocking sends that have completed, freeing their buffers */
void CIRCLE_worksend_check(CIRCLE_state_st* state);

/* wait for all outstanding sends to complete and free their buffers,
 * only valid once the cleanup barrier has completed */
void CIRCLE_worksend_wait(CIRCLE_state_st* state);

/* free memory allocated to track outstanding sends */
void CIRCLE_worksend_free(CIRCLE_state_st* state);

void CIRCLE_workreq_check(CIRCLE_internal_queue_t* queue,
                          CIRCLE_state_st* state,
                          int cleanup);

int32_t CIRCLE_request_work(CIRCLE_internal_queue_t* queue,
                            CIRCLE_state_st* state,
                            int cleanup);

void CIRCLE_send_no_work(CIRCLE_state_st* state, int32_t dest);

int8_t CIRCLE_extend_offsets(CIRCLE_state_st* st, int32_t size);

void CIRCLE_print_offsets(uint32_t* offsets, int32_t count);

void CIRCLE_bcast_abort(void);

#endif /* TOKEN_H */
