/*
 * csvvalid_aio - CSV validation using Linux AIO (libaio) with double-buffering
 * to overlap disk reads with CSV parsing.
 *
 * O_DIRECT bypasses the page cache and gives libaio truly non-blocking reads
 * on regular files.  Without O_DIRECT, io_submit() would still block because
 * the kernel falls back to synchronous reads once it can use the page cache.
 *
 * Constraints imposed by O_DIRECT:
 *   - buffer address must be aligned to the logical block size (4096 here)
 *   - file offset must be aligned to the logical block size
 *   - request size must be a multiple of the logical block size
 *
 * Build:
 *   gcc -O2 -o csvvalid_aio csvvalid_aio.c -lcsv -laio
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
#define BUF_SIZE  (64 * 1024)   /* must be a multiple of 4096 for O_DIRECT */
#endif
#define N_BUFS    2

static int
process_file(const char *path, struct csv_parser *p)
{
    int fd;
    io_context_t ctx = 0;
    struct iocb iocb;
    struct iocb *iocbp = &iocb;
    struct io_event event;
    void *bufs[N_BUFS];
    int cur = 0, next = 1, tmp;
    long long off = 0;
    long n_read;
    size_t pos = 0;
    size_t retval;
    int rc = 0;

    fd = open(path, O_RDONLY | O_DIRECT);
    if (fd < 0) {
        fprintf(stderr, "Failed to open %s: %s\n", path, strerror(errno));
        return -1;
    }

    for (int i = 0; i < N_BUFS; i++) {
        if (posix_memalign(&bufs[i], 4096, BUF_SIZE) != 0) {
            fprintf(stderr, "posix_memalign failed\n");
            while (--i >= 0) free(bufs[i]);
            close(fd);
            return -1;
        }
    }

    /* Queue depth 1: only one read in flight at a time per file */
    if (io_setup(1, &ctx) != 0) {
        fprintf(stderr, "io_setup failed: %s\n", strerror(errno));
        rc = -1;
        goto cleanup;
    }

    /* Kick off the very first read before entering the parse loop */
    io_prep_pread(&iocb, fd, bufs[cur], BUF_SIZE, off);
    off += BUF_SIZE;
    if (io_submit(ctx, 1, &iocbp) != 1) {
        fprintf(stderr, "io_submit failed: %s\n", strerror(errno));
        rc = -1;
        goto cleanup_ctx;
    }

    for (;;) {
        /* Block until the in-flight read completes */
        if (io_getevents(ctx, 1, 1, &event, NULL) != 1) {
            fprintf(stderr, "io_getevents failed: %s\n", strerror(errno));
            rc = -1;
            goto cleanup_ctx;
        }

        /* event.res holds the read's return value: bytes read or -errno */
        n_read = (long)event.res;
        if (n_read < 0) {
            fprintf(stderr, "Async read error on %s: %s\n",
                    path, strerror((int)-n_read));
            rc = -1;
            goto cleanup_ctx;
        }
        if (n_read == 0)
            break; /* EOF */

        /* Submit the next read into the idle buffer before parsing.
         * This is the key step: I/O and csv_parse() now run concurrently.
         * A short read means we hit EOF, so there is nothing left to prefetch. */
        int pending = 0;
        if (n_read == BUF_SIZE) {
            io_prep_pread(&iocb, fd, bufs[next], BUF_SIZE, off);
            off += BUF_SIZE;
            if (io_submit(ctx, 1, &iocbp) != 1) {
                fprintf(stderr, "io_submit failed: %s\n", strerror(errno));
                rc = -1;
                goto cleanup_ctx;
            }
            pending = 1;
        }

        /* Parse the buffer that just arrived while the next read is in flight */
        retval = csv_parse(p, bufs[cur], (size_t)n_read, NULL, NULL, NULL);
        if (retval != (size_t)n_read) {
            if (csv_error(p) == CSV_EPARSE)
                printf("%s: malformed at byte %lu\n", path,
                       (unsigned long)(pos + retval + 1));
            else
                printf("Error while processing %s: %s\n", path,
                       csv_strerror(csv_error(p)));
            rc = 1;
            /* io_destroy() cancels any in-flight operation */
            goto cleanup_ctx;
        }
        pos += (size_t)n_read;

        if (!pending)
            break;

        tmp = cur; cur = next; next = tmp;
    }

    if (rc == 0)
        printf("%s: well-formed\n", path);

cleanup_ctx:
    io_destroy(ctx);
cleanup:
    for (int i = 0; i < N_BUFS; i++)
        free(bufs[i]);
    close(fd);
    return rc;
}

int
main(int argc, char *argv[])
{
    struct csv_parser p;
    int i;

    if (argc < 2) {
        fprintf(stderr, "Usage: csvvalid_aio files\n");
        exit(EXIT_FAILURE);
    }

    if (csv_init(&p, CSV_STRICT) != 0) {
        fprintf(stderr, "Failed to initialize csv parser\n");
        exit(EXIT_FAILURE);
    }

    for (i = 1; i < argc; i++) {
        process_file(argv[i], &p);
        csv_fini(&p, NULL, NULL, NULL);
    }

    csv_free(&p);
    return EXIT_SUCCESS;
}
