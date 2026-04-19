/*
 * csvvalid_concurrent_aio - validate multiple CSV files concurrently using
 * Linux AIO (libaio).
 *
 * Structurally identical to csvvalid_concurrent.c but uses libaio instead of
 * io_uring.  The key difference is that each iocb must remain allocated and
 * stable in memory until its completion is collected — it is stored inside
 * file_ctx for this reason.  The io_event.data field carries the file_ctx
 * pointer back from the kernel so completions can be dispatched correctly.
 *
 * Build:
 *   gcc -O2 -I. -o csvvalid_concurrent_aio examples/csvvalid_concurrent_aio.c libcsv.c -laio
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <libaio.h>
#include <csv.h>

#ifndef BUF_SIZE
#define BUF_SIZE (512 * 1024)
#endif

struct file_ctx {
    int            fd;
    const char    *path;
    struct csv_parser parser;
    void          *bufs[2];
    struct iocb    iocb;        /* must remain valid until completion arrives */
    int            pending_buf;
    long long      offset;
    size_t         parse_pos;
    int            done;
    int            cleaned;
};

static int
submit_read(io_context_t ctx, struct file_ctx *fctx, int buf_idx)
{
    struct iocb  *iocbp = &fctx->iocb;
    io_prep_pread(iocbp, fctx->fd, fctx->bufs[buf_idx], BUF_SIZE, fctx->offset);
    /* Store the file_ctx pointer in iocb->data so io_event.data carries it back */
    iocbp->data      = (void *)fctx;
    fctx->pending_buf = buf_idx;
    fctx->offset     += BUF_SIZE;
    return io_submit(ctx, 1, &iocbp) == 1 ? 0 : -1;
}

static void
file_cleanup(struct file_ctx *fctx)
{
    if (fctx->cleaned) return;
    csv_fini(&fctx->parser, NULL, NULL, NULL);
    csv_free(&fctx->parser);
    for (int b = 0; b < 2; b++) { free(fctx->bufs[b]); fctx->bufs[b] = NULL; }
    close(fctx->fd);
    fctx->fd      = -1;
    fctx->cleaned = 1;
}

int
main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "Usage: csvvalid_concurrent_aio files...\n");
        return EXIT_FAILURE;
    }

    int n = argc - 1;
    struct file_ctx *files = calloc(n, sizeof(*files));
    if (!files) { perror("calloc"); return EXIT_FAILURE; }

    /* Queue depth: one slot per file for initial reads, one for overlap reads */
    io_context_t ctx = 0;
    if (io_setup(n * 2, &ctx) != 0) {
        perror("io_setup");
        free(files);
        return EXIT_FAILURE;
    }

    int in_flight = 0;

    for (int i = 0; i < n; i++) {
        struct file_ctx *fctx = &files[i];
        fctx->path    = argv[i + 1];
        fctx->fd      = -1;
        fctx->cleaned = 1;

        fctx->fd = open(fctx->path, O_RDONLY | O_DIRECT);
        if (fctx->fd < 0) {
            fprintf(stderr, "Failed to open %s: %s\n", fctx->path, strerror(errno));
            fctx->done = 1;
            continue;
        }

        int ok = 1;
        for (int b = 0; b < 2; b++) {
            if (posix_memalign(&fctx->bufs[b], 4096, BUF_SIZE) != 0) {
                fprintf(stderr, "posix_memalign failed for %s\n", fctx->path);
                ok = 0;
                break;
            }
        }
        if (!ok || csv_init(&fctx->parser, CSV_STRICT) != 0) {
            for (int b = 0; b < 2; b++) free(fctx->bufs[b]);
            close(fctx->fd);
            fctx->fd   = -1;
            fctx->done = 1;
            continue;
        }
        fctx->cleaned = 0;

        if (submit_read(ctx, fctx, 0) == 0) {
            in_flight++;
        } else {
            fprintf(stderr, "io_submit failed for %s\n", fctx->path);
            file_cleanup(fctx);
            fctx->done = 1;
        }
    }

    /* Event loop: collect completions until every submitted read is accounted for */
    while (in_flight > 0) {
        /* Collect up to in_flight events; block until at least one is ready */
        struct io_event events[64];
        int batch = in_flight < 64 ? in_flight : 64;
        int got = io_getevents(ctx, 1, batch, events, NULL);
        if (got < 0) {
            fprintf(stderr, "io_getevents: %s\n", strerror(-got));
            break;
        }

        for (int e = 0; e < got; e++) {
            struct file_ctx *fctx = (struct file_ctx *)events[e].data;
            long res              = (long)events[e].res;
            int  completed_buf    = fctx->pending_buf;
            in_flight--;

            /* Stray completion from a file that already hit a parse error */
            if (fctx->done) {
                file_cleanup(fctx);
                continue;
            }

            if (res < 0) {
                fprintf(stderr, "Read error on %s: %s\n", fctx->path, strerror((int)-res));
                file_cleanup(fctx);
                fctx->done = 1;
                continue;
            }

            if (res == 0) {
                printf("%s: well-formed\n", fctx->path);
                file_cleanup(fctx);
                fctx->done = 1;
                continue;
            }

            /* Submit the next read before parsing to overlap I/O with parsing */
            int submitted_next = 0;
            if (res == BUF_SIZE) {
                int next_buf = 1 - completed_buf;
                if (submit_read(ctx, fctx, next_buf) == 0) {
                    in_flight++;
                    submitted_next = 1;
                }
            }

            size_t parsed = csv_parse(&fctx->parser, fctx->bufs[completed_buf],
                                      (size_t)res, NULL, NULL, NULL);
            if (parsed != (size_t)res) {
                if (csv_error(&fctx->parser) == CSV_EPARSE)
                    printf("%s: malformed at byte %lu\n", fctx->path,
                           (unsigned long)(fctx->parse_pos + parsed + 1));
                else
                    printf("Error: %s: %s\n", fctx->path,
                           csv_strerror(csv_error(&fctx->parser)));
                fctx->done = 1;
                if (!submitted_next)
                    file_cleanup(fctx);
                continue;
            }
            fctx->parse_pos += (size_t)res;

            if (res < BUF_SIZE) {
                printf("%s: well-formed\n", fctx->path);
                file_cleanup(fctx);
                fctx->done = 1;
            }
        }
    }

    io_destroy(ctx);
    free(files);
    return EXIT_SUCCESS;
}
