/*
 * csvvalid_uring - CSV validation using io_uring (liburing) with double-buffering
 * to overlap disk reads with CSV parsing.
 *
 * io_uring uses two shared ring buffers (submission queue and completion queue)
 * between user space and the kernel, avoiding the per-operation syscall cost
 * of the older Linux AIO interface.
 *
 * O_DIRECT is still required for truly async reads on regular files: without it
 * the kernel services the read from the page cache synchronously even though the
 * submission appears async.
 *
 * Build:
 *   gcc -O2 -o csvvalid_uring csvvalid_uring.c -lcsv -luring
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
#define BUF_SIZE    (64 * 1024)  /* must be a multiple of 4096 for O_DIRECT */
#endif
#define N_BUFS      2
#define RING_DEPTH  4            /* submission queue depth; 2 would suffice here */

static int
process_file(const char *path, struct csv_parser *p)
{
    int fd;
    struct io_uring ring;
    struct io_uring_sqe *sqe;
    struct io_uring_cqe *cqe;
    void *bufs[N_BUFS];
    int cur = 0, next = 1, tmp;
    long long off = 0;
    int n_read;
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

    if (io_uring_queue_init(RING_DEPTH, &ring, 0) < 0) {
        fprintf(stderr, "io_uring_queue_init failed: %s\n", strerror(errno));
        rc = -1;
        goto cleanup;
    }

    /* Kick off the very first read before entering the parse loop */
    sqe = io_uring_get_sqe(&ring);
    io_uring_prep_read(sqe, fd, bufs[cur], BUF_SIZE, off);
    off += BUF_SIZE;
    if (io_uring_submit(&ring) < 0) {
        fprintf(stderr, "io_uring_submit failed: %s\n", strerror(errno));
        rc = -1;
        goto cleanup_ring;
    }

    for (;;) {
        /* Block until the in-flight read appears on the completion queue */
        if (io_uring_wait_cqe(&ring, &cqe) < 0) {
            fprintf(stderr, "io_uring_wait_cqe failed: %s\n", strerror(errno));
            rc = -1;
            goto cleanup_ring;
        }

        /* cqe->res mirrors the syscall return value: bytes read or -errno */
        n_read = cqe->res;
        io_uring_cqe_seen(&ring, cqe);  /* advance the consumer pointer */

        if (n_read < 0) {
            fprintf(stderr, "Async read error on %s: %s\n",
                    path, strerror(-n_read));
            rc = -1;
            goto cleanup_ring;
        }
        if (n_read == 0)
            break; /* EOF */

        /* Submit the next read into the idle buffer before parsing.
         * This is the key step: I/O and csv_parse() now run concurrently.
         * A short read means we hit EOF, so there is nothing left to prefetch. */
        int pending = 0;
        if (n_read == BUF_SIZE) {
            sqe = io_uring_get_sqe(&ring);
            io_uring_prep_read(sqe, fd, bufs[next], BUF_SIZE, off);
            off += BUF_SIZE;
            if (io_uring_submit(&ring) < 0) {
                fprintf(stderr, "io_uring_submit failed: %s\n", strerror(errno));
                rc = -1;
                goto cleanup_ring;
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
            /* io_uring_queue_exit() drains and cancels in-flight ops */
            goto cleanup_ring;
        }
        pos += (size_t)n_read;

        if (!pending)
            break;

        tmp = cur; cur = next; next = tmp;
    }

    if (rc == 0)
        printf("%s: well-formed\n", path);

cleanup_ring:
    io_uring_queue_exit(&ring);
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
        fprintf(stderr, "Usage: csvvalid_uring files\n");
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
