/*
 * csvvalid_concurrent - validate multiple CSV files concurrently using io_uring.
 *
 * All files are open simultaneously and reads for different files can be in
 * flight at the same time.  When a read completes, the next read for that file
 * is submitted before parsing begins, so the disk and CPU overlap both within
 * a single file (double-buffering) and across files (pipelined I/O).
 *
 * The event loop tracks "in_flight": the total number of submitted reads that
 * have not yet produced a CQE.  It exits only when that count reaches zero,
 * which guarantees that stray completions from cancelled files are drained
 * before any memory is freed.
 *
 * Build:
 *   gcc -O2 -I. -o csvvalid_concurrent examples/csvvalid_concurrent.c libcsv.c -luring
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <liburing.h>
#include <csv.h>

#ifndef BUF_SIZE
#define BUF_SIZE (512 * 1024)
#endif

struct file_ctx {
    int            fd;
    const char    *path;
    struct csv_parser parser;
    void          *bufs[2];
    int            pending_buf;   /* buf index of the current in-flight read */
    long long      offset;        /* file offset of the next read to submit */
    size_t         parse_pos;     /* bytes parsed so far, for error reporting */
    int            done;          /* no more reads to submit for this file */
    int            cleaned;       /* buffers/fd/parser already released */
};

static int
submit_read(struct io_uring *ring, struct file_ctx *ctx, int buf_idx)
{
    struct io_uring_sqe *sqe = io_uring_get_sqe(ring);
    if (!sqe) return -1;
    io_uring_prep_read(sqe, ctx->fd, ctx->bufs[buf_idx], BUF_SIZE, ctx->offset);
    io_uring_sqe_set_data(sqe, ctx);
    ctx->pending_buf = buf_idx;
    ctx->offset += BUF_SIZE;
    return 0;
}

static void
file_cleanup(struct file_ctx *ctx)
{
    if (ctx->cleaned) return;
    csv_fini(&ctx->parser, NULL, NULL, NULL);
    csv_free(&ctx->parser);
    for (int b = 0; b < 2; b++) { free(ctx->bufs[b]); ctx->bufs[b] = NULL; }
    close(ctx->fd);
    ctx->fd = -1;
    ctx->cleaned = 1;
}

int
main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "Usage: csvvalid_concurrent files...\n");
        return EXIT_FAILURE;
    }

    int n = argc - 1;
    struct file_ctx *files = calloc(n, sizeof(*files));
    if (!files) { perror("calloc"); return EXIT_FAILURE; }

    /* Ring depth: one slot per file for initial reads, plus one per file for
     * the overlap read.  n*2 ensures the SQ never fills during normal operation. */
    struct io_uring ring;
    if (io_uring_queue_init(n * 2, &ring, 0) < 0) {
        perror("io_uring_queue_init");
        free(files);
        return EXIT_FAILURE;
    }

    int in_flight = 0;

    /* Open all files and submit the first read for each */
    for (int i = 0; i < n; i++) {
        struct file_ctx *ctx = &files[i];
        ctx->path    = argv[i + 1];
        ctx->fd      = -1;
        ctx->cleaned = 1;   /* assume failure; cleared on success */

        ctx->fd = open(ctx->path, O_RDONLY | O_DIRECT);
        if (ctx->fd < 0) {
            fprintf(stderr, "Failed to open %s: %s\n", ctx->path, strerror(errno));
            ctx->done = 1;
            continue;
        }

        int ok = 1;
        for (int b = 0; b < 2; b++) {
            if (posix_memalign(&ctx->bufs[b], 4096, BUF_SIZE) != 0) {
                fprintf(stderr, "posix_memalign failed for %s\n", ctx->path);
                ok = 0;
                break;
            }
        }
        if (!ok || csv_init(&ctx->parser, CSV_STRICT) != 0) {
            for (int b = 0; b < 2; b++) free(ctx->bufs[b]);
            close(ctx->fd);
            ctx->fd = -1;
            ctx->done = 1;
            continue;
        }
        ctx->cleaned = 0;

        if (submit_read(&ring, ctx, 0) == 0) {
            in_flight++;
        } else {
            fprintf(stderr, "SQ full on init for %s\n", ctx->path);
            file_cleanup(ctx);
            ctx->done = 1;
        }
    }
    io_uring_submit(&ring);

    /* Event loop: run until every submitted read has produced a CQE */
    while (in_flight > 0) {
        struct io_uring_cqe *cqe;
        if (io_uring_wait_cqe(&ring, &cqe) < 0) {
            perror("io_uring_wait_cqe");
            break;
        }

        struct file_ctx *ctx = io_uring_cqe_get_data(cqe);
        int res              = cqe->res;
        int completed_buf    = ctx->pending_buf;
        io_uring_cqe_seen(&ring, cqe);
        in_flight--;

        /* Stray completion from a file that already hit a parse error.
         * A read was in flight when the error occurred; drain it now. */
        if (ctx->done) {
            file_cleanup(ctx);
            continue;
        }

        if (res < 0) {
            fprintf(stderr, "Read error on %s: %s\n", ctx->path, strerror(-res));
            file_cleanup(ctx);
            ctx->done = 1;
            continue;
        }

        /* res==0: EOF landed exactly on a BUF_SIZE boundary */
        if (res == 0) {
            printf("%s: well-formed\n", ctx->path);
            file_cleanup(ctx);
            ctx->done = 1;
            continue;
        }

        /* Submit the next read before parsing so I/O and parse overlap.
         * Track whether we actually submitted so we know whether a stray
         * completion is coming if parsing below fails. */
        int submitted_next = 0;
        if (res == BUF_SIZE) {
            int next_buf = 1 - completed_buf;
            if (submit_read(&ring, ctx, next_buf) == 0) {
                io_uring_submit(&ring);
                in_flight++;
                submitted_next = 1;
            }
        }

        /* Parse the buffer that just arrived */
        size_t parsed = csv_parse(&ctx->parser, ctx->bufs[completed_buf],
                                  (size_t)res, NULL, NULL, NULL);
        if (parsed != (size_t)res) {
            if (csv_error(&ctx->parser) == CSV_EPARSE)
                printf("%s: malformed at byte %lu\n", ctx->path,
                       (unsigned long)(ctx->parse_pos + parsed + 1));
            else
                printf("Error: %s: %s\n", ctx->path,
                       csv_strerror(csv_error(&ctx->parser)));
            ctx->done = 1;
            /* If a next read is in flight, its CQE will hit the stray path
             * above and call file_cleanup.  Otherwise clean up immediately. */
            if (!submitted_next)
                file_cleanup(ctx);
            continue;
        }
        ctx->parse_pos += (size_t)res;

        /* Short read: this was the last chunk.  File is complete. */
        if (res < BUF_SIZE) {
            printf("%s: well-formed\n", ctx->path);
            file_cleanup(ctx);
            ctx->done = 1;
        }
    }

    io_uring_queue_exit(&ring);
    free(files);
    return EXIT_SUCCESS;
}
