/**
 * @file
 *
 * Test for the Prometheus textfile output (CIRCLE_METRICS_DIR).
 *
 * The behaviour worth pinning down is the file's lifecycle rather than any
 * single number in it: every rank must write a file while it is working, and
 * a rank that finishes cleanly must take its own file away again.  Leaving it
 * behind is not a cosmetic problem -- node_exporter's textfile collector has
 * no expiry and re-reads the directory on every scrape, so a finished job's
 * queue depth would be re-exported as the current queue depth indefinitely.
 *
 * This program only provides a job that runs long enough for the driver
 * script to look at the directory while it is still going; metrics_test.sh
 * makes the assertions.
 */

#include <mpi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "libcircle.h"

/* How long to keep working.  Long enough that a driver polling once a
 * second sees the directory populated mid-run, short enough not to
 * noticeably slow "make check". */
#define RUN_SECONDS 4.0

/* Items rank 0 seeds, enough that work gets shared rather than one rank
 * finishing everything before the others ask. */
#define SEED_ITEMS 512

static double start_time;
static long   items_processed;

static void create_work(CIRCLE_handle* handle)
{
    char item[256];
    long i;

    for(i = 0; i < SEED_ITEMS; i++) {
        snprintf(item, sizeof(item), "/metrics/test/item/%ld", i);
        handle->enqueue(item);
    }
}

static void process_work(CIRCLE_handle* handle)
{
    char item[CIRCLE_MAX_STRING_LEN];

    if(handle->dequeue(item) < 0) {
        return;
    }

    items_processed++;

    /* Keep the queue from draining until we are past the deadline, so the
     * run lasts about RUN_SECONDS whatever the rank count turns out to be.
     * Replacing one item with one item keeps the queue depth flat and
     * bounded rather than growing without limit. */
    if(MPI_Wtime() - start_time < RUN_SECONDS) {
        char next[256];
        snprintf(next, sizeof(next), "%s/%ld", item, items_processed);
        handle->enqueue(next);

        /* a little real work, so the rank is not just spinning */
        struct timespec ts;
        ts.tv_sec  = 0;
        ts.tv_nsec = 1000000; /* 1 ms */
        nanosleep(&ts, NULL);
    }
}

int main(int argc, char* argv[])
{
    MPI_Init(&argc, &argv);

    int rank;
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);

    /* Unlike the deadlock test this one does not need peers: a single rank
     * still writes a file and still has to clean it up, which is the whole
     * of what is being checked.  So no minimum rank count here. */

    start_time = MPI_Wtime();

    CIRCLE_init(argc, argv, CIRCLE_SPLIT_EQUAL | CIRCLE_TERM_TREE);
    CIRCLE_enable_logging(CIRCLE_LOG_ERR);

    CIRCLE_cb_create(&create_work);
    CIRCLE_cb_process(&process_work);

    CIRCLE_begin();

    CIRCLE_finalize();

    if(rank == 0) {
        printf("processed %ld items on rank 0\n", items_processed);
    }

    MPI_Finalize();

    return 0;
}
