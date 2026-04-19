/*
 * csvvalid_threaded - CSV validation with I/O and parsing on separate threads.
 *
 * This is a hand-written model of what a compiler applying Decoupled Software
 * Pipelining (DSWP) might generate from the sequential csvvalid.c.
 *
 * The compiler transformation would:
 *   1. Build a data-dependency graph of the loop body.
 *   2. Classify nodes: read() → I/O stage, csv_parse() → CPU stage.
 *   3. Identify that csv_parse[i] depends on read[i] (data), but read[i+1]
 *      only depends on the position counter from csv_parse[i], not the buffer
 *      contents — so the two stages can run concurrently with separate buffers.
 *   4. Insert a two-slot buffer queue between the I/O and CPU stages.
 *   5. Assign the I/O stage to the main thread (io_uring event loop) and the
 *      CPU stage to one worker thread per file (outer loop is parallel-for).
 *
 * Buffer ownership protocol (two queues per file):
 *
 *   to_worker  (I/O → worker):  filled buffers waiting to be parsed
 *   to_io      (worker → I/O):  free buffers available for the next read
 *
 *   I/O thread:  pop free buf → submit read → on completion → push to_worker
 *                              then pop free buf for next read (blocks if
 *                              worker is slower than disk — natural backpressure)
 *   Worker:      pop from to_worker → csv_parse → push to_io
 *
 * A sentinel (len == 0) on to_worker tells the worker to exit.
 *
 * IORING_SETUP_SQPOLL (enabled via -DSQPOLL=1):
 *   A kernel thread polls the SQ continuously, eliminating the io_uring_submit()
 *   syscall overhead.  Most beneficial at high submission rates or on very fast
 *   storage where syscall latency is a meaningful fraction of read latency.
 *
 * Build:
 *   gcc -O2 -I. -o csvvalid_threaded \
 *       examples/csvvalid_threaded.c libcsv.c -luring -lpthread
 *
 *   gcc -O2 -I. -DSQPOLL=1 -o csvvalid_threaded_sqpoll \
 *       examples/csvvalid_threaded.c libcsv.c -luring -lpthread
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <liburing.h>
#include <csv.h>

#ifndef BUF_SIZE
#define BUF_SIZE (512 * 1024)
#endif

/* ---- Two-slot blocking queue ------------------------------------------- */
/* Used both for to_worker (filled buffers) and to_io (free buffers).        */

#define QUEUE_DEPTH 2

struct buf_item {
    void  *ptr;
    size_t len;   /* 0 = sentinel: worker should drain and exit */
};

struct buf_queue {
    struct buf_item slots[QUEUE_DEPTH];
    int             head, tail, count;
    pthread_mutex_t mu;
    pthread_cond_t  not_empty;
    pthread_cond_t  not_full;
};

static void q_init(struct buf_queue *q) {
    q->head = q->tail = q->count = 0;
    pthread_mutex_init(&q->mu, NULL);
    pthread_cond_init(&q->not_empty, NULL);
    pthread_cond_init(&q->not_full, NULL);
}

static void q_push(struct buf_queue *q, void *ptr, size_t len) {
    pthread_mutex_lock(&q->mu);
    while (q->count == QUEUE_DEPTH)
        pthread_cond_wait(&q->not_full, &q->mu);
    q->slots[q->tail] = (struct buf_item){ ptr, len };
    q->tail = (q->tail + 1) % QUEUE_DEPTH;
    q->count++;
    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->mu);
}

static struct buf_item q_pop(struct buf_queue *q) {
    pthread_mutex_lock(&q->mu);
    while (q->count == 0)
        pthread_cond_wait(&q->not_empty, &q->mu);
    struct buf_item s = q->slots[q->head];
    q->head = (q->head + 1) % QUEUE_DEPTH;
    q->count--;
    pthread_cond_signal(&q->not_full);
    pthread_mutex_unlock(&q->mu);
    return s;
}

/* ---- Per-file context --------------------------------------------------- */

struct file_ctx {
    int            fd;
    const char    *path;
    void          *bufs[QUEUE_DEPTH]; /* buffer pool — for alloc/free only */
    void          *inflight_buf;      /* buf currently submitted to io_uring */
    long long      offset;            /* next read offset */
    int            done;              /* no more reads to submit */

    struct buf_queue to_worker;       /* I/O thread  → worker thread */
    struct buf_queue to_io;           /* worker thread → I/O thread  */

    /* Written by worker, read by main after pthread_join */
    int     parse_ok;    /* 1 = well-formed, 0 = malformed, -1 = error */
    size_t  error_pos;
};

/* ---- Worker thread (CPU stage) ----------------------------------------- */

static void *worker_thread(void *arg)
{
    struct file_ctx *ctx = arg;
    struct csv_parser p;
    size_t pos = 0;

    ctx->parse_ok = 1;

    if (csv_init(&p, CSV_STRICT) != 0) {
        ctx->parse_ok = -1;
        /* Drain the queue so the I/O thread never blocks on to_worker */
        for (;;) {
            struct buf_item it = q_pop(&ctx->to_worker);
            if (it.len == 0) break;
            q_push(&ctx->to_io, it.ptr, 0);
        }
        return NULL;
    }

    for (;;) {
        struct buf_item it = q_pop(&ctx->to_worker);

        if (it.len == 0) {
            /* Sentinel: no more data */
            csv_fini(&p, NULL, NULL, NULL);
            csv_free(&p);
            break;
        }

        size_t parsed = csv_parse(&p, it.ptr, it.len, NULL, NULL, NULL);

        /* Return the buffer before checking for errors so the I/O thread
         * can immediately reuse it regardless of parse outcome. */
        q_push(&ctx->to_io, it.ptr, 0);

        if (parsed != it.len) {
            ctx->parse_ok = (csv_error(&p) == CSV_EPARSE) ? 0 : -1;
            ctx->error_pos = pos + parsed + 1;
            /* Drain remaining items so the I/O thread doesn't deadlock */
            for (;;) {
                struct buf_item drain = q_pop(&ctx->to_worker);
                if (drain.len == 0) break;
                q_push(&ctx->to_io, drain.ptr, 0);
            }
            csv_fini(&p, NULL, NULL, NULL);
            csv_free(&p);
            break;
        }
        pos += it.len;
    }

    return NULL;
}

/* ---- I/O thread helpers ------------------------------------------------- */

static int io_submit_read(struct io_uring *ring, struct file_ctx *ctx, void *buf)
{
    struct io_uring_sqe *sqe = io_uring_get_sqe(ring);
    if (!sqe) return -1;
    io_uring_prep_read(sqe, ctx->fd, buf, BUF_SIZE, ctx->offset);
    io_uring_sqe_set_data(sqe, ctx);
    ctx->inflight_buf = buf;
    ctx->offset      += BUF_SIZE;
    return 0;
}

/* ---- Main --------------------------------------------------------------- */

int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "Usage: csvvalid_threaded files...\n");
        return EXIT_FAILURE;
    }

    int n = argc - 1;
    struct file_ctx *files   = calloc(n, sizeof(*files));
    pthread_t       *threads = calloc(n, sizeof(*threads));
    if (!files || !threads) { perror("calloc"); return EXIT_FAILURE; }

    unsigned ring_flags = 0;
#if SQPOLL
    ring_flags |= IORING_SETUP_SQPOLL;
#endif
    struct io_uring ring;
    if (io_uring_queue_init(n * QUEUE_DEPTH, &ring, ring_flags) < 0) {
        perror("io_uring_queue_init");
        free(files); free(threads);
        return EXIT_FAILURE;
    }

    int in_flight = 0;

    /* Open files, wire up queues, submit first read per file */
    for (int i = 0; i < n; i++) {
        struct file_ctx *ctx = &files[i];
        ctx->path     = argv[i + 1];
        ctx->fd       = -1;
        ctx->parse_ok = 1;
        ctx->done     = 1; /* assume failure until we succeed below */

        ctx->fd = open(ctx->path, O_RDONLY | O_DIRECT);
        if (ctx->fd < 0) {
            fprintf(stderr, "Failed to open %s: %s\n", ctx->path, strerror(errno));
            continue;
        }

        int ok = 1;
        for (int b = 0; b < QUEUE_DEPTH; b++) {
            if (posix_memalign(&ctx->bufs[b], 4096, BUF_SIZE) != 0) {
                fprintf(stderr, "posix_memalign failed for %s\n", ctx->path);
                ok = 0;
                break;
            }
        }
        if (!ok) {
            for (int b = 0; b < QUEUE_DEPTH; b++) free(ctx->bufs[b]);
            close(ctx->fd); ctx->fd = -1;
            continue;
        }

        q_init(&ctx->to_worker);
        q_init(&ctx->to_io);

        /* Seed to_io with all buffers except the one we submit now */
        for (int b = 1; b < QUEUE_DEPTH; b++)
            q_push(&ctx->to_io, ctx->bufs[b], 0);

        if (io_submit_read(&ring, ctx, ctx->bufs[0]) != 0) {
            fprintf(stderr, "SQ full on init for %s\n", ctx->path);
            for (int b = 0; b < QUEUE_DEPTH; b++) free(ctx->bufs[b]);
            close(ctx->fd); ctx->fd = -1;
            continue;
        }

        ctx->done = 0;
        in_flight++;
    }

    /* Start one worker thread per successfully opened file */
    for (int i = 0; i < n; i++)
        if (!files[i].done)
            pthread_create(&threads[i], NULL, worker_thread, &files[i]);

    io_uring_submit(&ring);

    /* I/O event loop */
    while (in_flight > 0) {
        struct io_uring_cqe *cqe;
        if (io_uring_wait_cqe(&ring, &cqe) < 0) {
            perror("io_uring_wait_cqe");
            break;
        }

        struct file_ctx *ctx    = io_uring_cqe_get_data(cqe);
        int              res    = cqe->res;
        void            *cbuf   = ctx->inflight_buf;
        io_uring_cqe_seen(&ring, cqe);
        in_flight--;

        if (res < 0) {
            fprintf(stderr, "Read error on %s: %s\n", ctx->path, strerror(-res));
            q_push(&ctx->to_worker, NULL, 0); /* sentinel */
            ctx->done = 1;
            continue;
        }

        if (res == 0) {
            /* EOF landed exactly on a BUF_SIZE boundary */
            q_push(&ctx->to_io, cbuf, 0);    /* return unused buf */
            q_push(&ctx->to_worker, NULL, 0); /* sentinel */
            ctx->done = 1;
            continue;
        }

        /* Hand the completed buffer to the worker */
        q_push(&ctx->to_worker, cbuf, (size_t)res);

        if (res == BUF_SIZE) {
            /* Get a free buffer from the worker (may block if both buffers are
             * in use — the natural backpressure point when CPU < disk speed).
             * In a production event loop you would use a non-blocking pop here
             * and defer the submission until to_io has a buffer available. */
            struct buf_item free_item = q_pop(&ctx->to_io);
            if (io_submit_read(&ring, ctx, free_item.ptr) == 0) {
                io_uring_submit(&ring);
                in_flight++;
            } else {
                fprintf(stderr, "SQ full for %s\n", ctx->path);
                q_push(&ctx->to_worker, NULL, 0);
                ctx->done = 1;
            }
        } else {
            /* Short read: last chunk is already queued; send sentinel */
            q_push(&ctx->to_worker, NULL, 0);
            ctx->done = 1;
        }
    }

    /* Join workers and report */
    for (int i = 0; i < n; i++) {
        if (files[i].fd < 0 && files[i].done && !threads[i])
            continue; /* never opened */

        pthread_join(threads[i], NULL);

        switch (files[i].parse_ok) {
        case  1: printf("%s: well-formed\n", files[i].path); break;
        case  0: printf("%s: malformed at byte %lu\n", files[i].path,
                        (unsigned long)files[i].error_pos); break;
        default: printf("Error: %s\n", files[i].path); break;
        }

        for (int b = 0; b < QUEUE_DEPTH; b++) free(files[i].bufs[b]);
        if (files[i].fd >= 0) close(files[i].fd);
    }

    io_uring_queue_exit(&ring);
    free(files);
    free(threads);
    return EXIT_SUCCESS;
}
