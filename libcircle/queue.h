#ifndef INTERNAL_QUEUE_H
#define INTERNAL_QUEUE_H

#include<stdint.h>

/* The initial queue size for malloc. */
#ifndef CIRCLE_INITIAL_INTERNAL_QUEUE_SIZE
#define CIRCLE_INITIAL_INTERNAL_QUEUE_SIZE 4096
#endif

typedef struct CIRCLE_internal_queue_t {
    char* base;         /* Base of the memory pool */
    size_t bytes;       /* current capacity of queue in bytes */
    uintptr_t head;     /* The location of the next free byte */
    uintptr_t* strings; /* The string data */
    int32_t str_count;  /* The maximum number of strings the queue can hold */
    int32_t count;      /* The number of actively queued strings */

    /* High water marks, reported by CIRCLE_INSTRUMENT.  These only ever
     * grow, so they survive the queue draining between samples. */
    int32_t max_count;  /* most strings held at once */
    size_t max_bytes;   /* most string pool bytes in use at once */
    size_t max_alloc;   /* most memory the queue has held at once */

    /* Lifetime counters, reported by CIRCLE_INSTRUMENT.  Like the marks
     * above they are always maintained, since a run that wanted them
     * would otherwise have to be repeated.
     *
     * pushes counts only work this rank generated itself; work arriving
     * from a peer is written into the queue in place rather than pushed,
     * and is counted by the state's recv_items instead.  The two together
     * account for everything that ever entered this queue.
     *
     * The extend counts are why the queue costs what it does: each one is
     * a realloc that grows the pool or the offset array and never gives
     * the memory back, so a rank whose alloc is far above what it holds
     * got there through these. */
    uint64_t pushes;        /* items pushed by the local create/process callback */
    uint64_t pops;          /* items handed to the local process callback */
    uint64_t pool_extends;  /* times the string pool was grown */
    uint64_t slot_extends;  /* times the string offset array was grown */
    size_t item_bytes_max;  /* longest item ever pushed, including its nul */
} CIRCLE_internal_queue_t;

CIRCLE_internal_queue_t* CIRCLE_internal_queue_init(void);
int8_t CIRCLE_internal_queue_free(CIRCLE_internal_queue_t* qp);

int8_t CIRCLE_internal_queue_push(CIRCLE_internal_queue_t* qp, char* str);
int8_t CIRCLE_internal_queue_pop(CIRCLE_internal_queue_t* qp, char* str);
void CIRCLE_internal_queue_mark(CIRCLE_internal_queue_t* qp);

void CIRCLE_internal_queue_dump(CIRCLE_internal_queue_t* qp);
void CIRCLE_internal_queue_print(CIRCLE_internal_queue_t* qp);

int8_t CIRCLE_internal_queue_write(CIRCLE_internal_queue_t* qp, int rank);
int8_t CIRCLE_internal_queue_read(CIRCLE_internal_queue_t* qp, int rank);
int8_t CIRCLE_internal_queue_extend(CIRCLE_internal_queue_t* qp, size_t size);
int8_t CIRCLE_internal_queue_str_extend(CIRCLE_internal_queue_t* qp, int32_t count);

#endif /* QUEUE_H */
