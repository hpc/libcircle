libcircle
=========
libcircle is an API for distributing embarrassingly parallel workloads using self-stabilization. Details on the algorithms used may be found at <http://dl.acm.org/citation.cfm?id=2389114>.

Dependencies
------------
* MPI <https://www.mpi-forum.org/>
* e.g., Open MPI  <http://www.open-mpi.org/>

Compile and install
-------------------
The current build status is: [![build](https://github.com/hpc/libcircle/actions/workflows/build.yml/badge.svg)](https://github.com/hpc/libcircle/actions/workflows/build.yml)

When building from a git clone, generate the build system first with
`./autogen.sh`; release tarballs already ship a `configure` script.

```
./autogen.sh
./configure
make all check
sudo make install
```

To enable output from libcircle (including fatal errors), run configure with
"--enable-loglevel=number" where "number" is one of the following options:

* "1" fatal errors only.
* "2" errors and lower log levels.
* "3" warnings and lower log levels.
* "4" info messages on internal operations and lower log levels.
* "5" fine grained debug messages and lower log levels.

RPM Build and Install
---------------------
To build an RPM, use the following instructions:

1. ```rpmbuild -ta libcircle-<version>.tar.gz```
2. ```rpm --install <the appropriate RPM files>```

Instrumentation
---------------
libcircle can report what each rank is doing and what it is holding, which is
how a job that collapsed onto one rank or ran a node out of memory gets
diagnosed after the fact.  Two sinks are available and either one can be used
on its own; both are off unless their environment variable is set, and when
neither is set none of the counters behind them are maintained.

### A log line per rank

```
CIRCLE_INSTRUMENT=<seconds>
```

Writes a `[CIRCLEINSTR]` line to stdout from every rank every `<seconds>`,
and one more marked `FINAL` as the rank leaves the work loop.  Take the
maximum over the FINAL lines of all ranks for a job's peak.

### Prometheus metrics per rank

```
CIRCLE_METRICS_DIR=<directory>
```

Writes `<directory>/circle_<jobid>_<host>_r<rank>_i<n>.prom` in the Prometheus
text exposition format, normally into the directory node_exporter's textfile
collector reads.  Each rank rewrites its own file in place, so a scrape always
finds that rank's current state, and a rank that dies leaves its last write
behind -- which is what lets a rank the kernel killed still say how much memory
it was holding when it died.  Writes go to a dotfile and are renamed into
place, so the collector never sees a half-written file.  What happens to the
file when a rank finishes is below.

```
CIRCLE_METRICS_INTERVAL=<seconds>   # default: CIRCLE_INSTRUMENT's interval, else 60
CIRCLE_METRICS_JOB=<tag>            # default: $SLURM_JOB_ID, else the pid
```

`CIRCLE_METRICS_INTERVAL=0` writes only the final sample.  The job tag keeps
one run's files, and one run's series, apart from the next: two jobs sharing a
node would otherwise write the same path, and since the collector unions the
directory, an overlap would be a duplicate label set and would fail the whole
node's scrape.  Every sample carries `rank`, `host`, `jobid` and `invocation`
labels, the last of which separates the passes of a program that runs libcircle
more than once.

Metrics are named `circle_*` and cover the queue (items, slots, pool bytes in
use, bytes allocated, and the reallocations that got it there), work transfer
(items and transfers shared and received, bytes in flight, sends outstanding,
transfers refused to keep those bytes bounded), demand in both directions
(requests sent and received, no-work replies sent and received), where the
rank's time went (seconds in the process callback, seconds starved, loop
iterations) and what the whole process costs (resident size, heap, and the
mmap'd part of it).  Lifetime peaks are reported alongside the instantaneous
values, since `max_over_time()` can only see the samples it was given and a
rank can die between two of them.

The `delta`, `rate` and `cbfrac` fields of the log line are deliberately
absent: `rate()` over the counters recomputes all three, and a pre-averaged
value would disagree with it at the edges of an interval.

```
CIRCLE_METRICS_KEEP=<0|1>           # default: 0, remove the file on a clean exit
```

A rank that finishes cleanly removes its own file.  Nothing downstream would
do it instead: the textfile collector re-reads the directory on every scrape
and re-exports what it finds with the time of that scrape, not the time the
file was written, so a leftover file does not fade out -- a finished rank's
queue depth is reported as the current queue depth indefinitely.  Deleting
costs nothing already scraped, since Prometheus keeps those samples under its
own retention and the file is only the surface they were read from.

A rank that *failed* keeps its file, which is the point of the asymmetry: once
a job is over, a file still present means something went wrong with the rank
that wrote it.  Which thing went wrong is readable from the file --
`circle_rank_error` is 1 for a rank that died through libcircle's MPI error
handler, while a rank the kernel killed outright could write nothing more and
is left with `circle_rank_active` still 1 and a `circle_sample_timestamp_seconds`
that stopped advancing.  That second bucket holds more than one cause -- an OOM
kill, any other signal, and the few failure paths that call `exit()` directly
all land in it.  Shortening `CIRCLE_METRICS_INTERVAL` is what narrows
how much the second case loses.

`CIRCLE_METRICS_KEEP=1` keeps the file after a clean exit too, for a consumer
that is not node_exporter: one that reads the directory once, or archives it,
and does its own cleanup.  `CIRCLE_METRICS_INTERVAL=0` implies it, since a
final-only run that deleted its only sample would leave nothing at all.

Still worth planning for: one `rank` label per rank means one series per rank
per metric, which is fine for Prometheus to store but a lot to put on one
graph.  Aggregate with `max by (jobid)` or `topk` rather than plotting every
rank.  And since a failed rank's file is deliberately left behind, a cluster
that fails jobs repeatedly still wants something sweeping the directory
eventually -- just as a backstop now, not as the mechanism.

`tests/metrics_test.sh` covers the lifecycle: that the files appear while the
ranks are working, that a clean exit leaves the directory empty with no
temporary files, that `CIRCLE_METRICS_KEEP=1` and `CIRCLE_METRICS_INTERVAL=0`
retain them, and that an unwritable directory does not fail the run.

Developer API Information
-------------------------
The basic program flow when using libcircle is the following:

1. Define callbacks which enqueue or dequeue strings from the queue.
2. Execute the program.

```C
#include <libcircle.h>

/* An example of a create callback defined by your program */
void my_create_some_work(CIRCLE_handle *handle)
{
    /*
     * This is where you should generate work that needs to be processed.
     * For example, if your goal is to lstat files on a large filesystem,
     * this is where you would readdir() and and enqueue directory names.
     *
     * This should be a small amount of work. For example, only enqueue the
     * filenames from a single directory.
     *
     * By default, the create callback is only executed on the root
     * process, i.e., the process whose call to CIRCLE_init returns 0.
     * If the CIRCLE_CREATE_GLOBAL option flag is specified, the create
     * callback is invoked on all processes.
     */
    while((data_to_process = readdir(...)) != NULL)
    {
        handle->enqueue(data_to_process);
    }
}

/* An example of a process callback defined by your program. */
void my_process_some_work(CIRCLE_handle *handle)
{
    /*
     * This is where work should be processed. For example, this is where you
     * should lstat one of the files which was placed on the queue by your
     * create_some_work callback. Again, you should try to keep this short and
     * block as little as possible.
     */
    handle->dequeue(&my_data);
    ...
    finished_work = lstat(my_data, ...);
    ...
    store_in_database(finished_work);
}

/*
 * Initialize state required by libcircle. Arguments should be those passed in
 * by the launching process. argc is a pointer to the number of arguments,
 * argv is the argument vector. The return value is the MPI rank of the current
 * process.
 */
int rank = CIRCLE_init(&argc, argv, CIRCLE_DEFAULT_FLAGS);

/*
 * Processing and creating work is done through callbacks. Here's how we tell
 * libcircle about our function which creates the initial work. For MPI nerds,
 * this is your rank 0 process.
 */
CIRCLE_cb_create(&my_create_some_work);

/*
 * After you give libcircle a way to create work, you need to tell it how that
 * work should be processed.
 */
CIRCLE_cb_process(&my_process_some_work);

/*
 * Now that everything is setup, lets execute everything.
 */
CIRCLE_begin();

/*
 * Finally, give libcircle a chance to clean up after itself.
 */
CIRCLE_finalize();
```

Options
-------
The following bit flags can be OR'ed together and passed as the third
parameter to CIRCLE_init or at anytime through CIRCLE_set_options before
calling CIRCLE_begin:

* CIRCLE_SPLIT_RANDOM - randomly divide items among processes requesting work
* CIRCLE_SPLIT_EQUAL - equally divide items among processes requesting work
* CIRCLE_CREATE_GLOBAL - invoke create callback on all processes, instead of just the rank 0 process
* CIRCLE_TERM_TREE - use tree-based termination detection, instead of ring-based token passing

Reductions
----------
When enabled, libcircle periodically executes a global,
user-defined reduction operation based on a time specified by the user.
A final reduction executes after the work loop terminates.
To use the optional reduction:

1. Define and register three callback functions with libcircle:
 * CIRCLE_cb_reduce_init - This function is called once on each process for each reduction invocation to capture the initial contribution from that process to the reduction.
 * CIRCLE_cb_reduce_op - This function is called each time libcircle needs to combine two reduction values.  It defines the reduction operation.
 * CIRCLE_cb_reduce_fini - This function is called once on the root process to output the final reduction result.
2. Update the value of reduction variable(s) within the CIRCLE_cb_process callback as work items are dequeued and processed by libcircle.
3. Specify the time period between consecutive reductions with a call to CIRCLE_set_reduce_period to enable them.

The example below shows how to use reductions to periodically print
the number of items processed.
Each process counts the number of items it has processed locally.
The reducton computes the global sum across processes,
and it prints the global sum along with the average rate.

```C
/*
 * a global variable to capture start time
 * so that we can compute an average rate
 */
double reduce_start;

/*
 * a global variable to count number of items processed
 * on the local process
 */
uint64_t reduce_count;

/*
 * The reduce_init callback provides the memory address and size of the
 * variable(s) to use as input on each process to the reduction
 * operation.  One can specify an arbitrary block of data as input.
 * When a new reduction is started, libcircle invokes this callback on
 * each process to snapshot the memory block specified in the call to
 * CIRCLE_reduce.  The library makes a memcpy of the memory block, so
 * its contents can be safely changed or go out of scope after the call
 * to CIRCLE_reduce returns.
 */
void reduce_init(void)
{
    /*
     * We give the starting memory address and size of a memory
     * block that we want libcircle to capture on this process when
     * it starts a new reduction operation.
     *
     * In this example, we capture a single uint64_t value,
     * which is the global reduce_count variable.
     */
    CIRCLE_reduce(&reduce_count, sizeof(uint64_t));
}

/*
 * On intermediate nodes of the reduction tree, libcircle invokes the
 * reduce_op callback to reduce two data buffers.  The starting
 * address and size of each data buffer are provided as input
 * parameters to the callback function.  An arbitrary reduction
 * operation can be executed.  Then libcircle snapshots the memory
 * block specified in the call to CIRCLE_reduce to capture the partial
 * result.  The library makes a memcpy of the memory block, so its
 * contents can be safely changed or go out of scope after the call to
 * CIRCLE_reduce returns.
 *
 * Note that the sizes of the input buffers do not have to be the same,
 * and the output buffer does not need to be the same size as either
 * input buffer.  For example, one could concatentate buffers so that
 * the reduction actually performs a gather operation.
 */
void reduce_op(const void* buf1, size_t size1, const void* buf2, size_t size2)
{
    /*
     * Here we are given the starting address and size of two input
     * buffers.  These could be the initial memory blocks copied during
     * reduce_init, or they could be intermediate results copied from a
     * reduce_op call.  We can execute an arbitrary operation on these
     * input buffers and then we save the partial result to a call
     * to CIRCLE_reduce.
     *
     * In this example, we sum two input uint64_t values and
     * libcircle makes a copy of the result when we call CIRCLE_reduce.
     */
    uint64_t a = *(const uint64_t*) buf1;
    uint64_t b = *(const uint64_t*) buf2;
    uint64_t sum = a + b;
    CIRCLE_reduce(&sum, sizeof(uint64_t));
}

/*
 * The reduce_fini callback is only invoked on the root process.  It
 * provides a buffer holding the final reduction result as in input
 * parameter. Typically, one might print the result in this callback.
 */
void reduce_fini(const void* buf, size_t size)
{
    /*
     * In this example, we get the reduced sum from the input buffer,
     * and we compute the average processing rate.  We then print
     * the count, time, and rate of items processed.
     */

    // get result of reduction
    uint64_t count = *(const uint64_t*) buf;

    // get current time
    double now = MPI_Wtime();

    // compute average processing rate since we started
    double rate = 0.0;
    double secs = now - reduce_start;
    if (secs > 0.0) {
        rate = (double)count / secs;
    }

    // print current count, time, and rate to stdout
    printf("Processed %llu items in %f secs (%f items/sec) ...\n",
        (unsigned long long)count, secs, rate);
    fflush(stdout);
}

/*
 * Modify our CIRCLE_cb_process callback to increment our reduction
 * counter to count each item we process
 */
void my_process_some_work(CIRCLE_handle *handle)
{
    handle->dequeue(&my_data);

    // Do stuff with my_data ...

    /*
     * Update the variable that we use to count the number of
     * items we have processed.  libcircle will periodically
     * snapshot this variable as input to a reduction operation
     * due to our reduce_init callback that provides the memory
     * address and size of this variable to CIRCLE_reduce.
     */
    reduce_count++;
}

/*
 * Initialize variables for reductions
 */
reduce_start = MPI_Wtime(); // capture the start time
reduce_count = 0; // set our count to 0

/*
 * Register our 3 reduction callback functions.
 */
CIRCLE_cb_reduce_init(&reduce_init);
CIRCLE_cb_reduce_op(&reduce_op);
CIRCLE_cb_reduce_fini(&reduce_fini);

/*
 * Specify time period between consecutive reductions.
 * Here we set a time period of 10 seconds.
 */
CIRCLE_set_reduce_period(10);

/*
 * Then do all of the regular libcircle stuff
 */
CIRCLE_cb_create(&my_create_some_work);
CIRCLE_cb_process(&my_process_some_work);
CIRCLE_begin();
CIRCLE_finalize();
```
