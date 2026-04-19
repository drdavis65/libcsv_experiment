# Async File I/O on Linux: libaio and io_uring

A practical guide using the `csvvalid_aio.c` and `csvvalid_uring.c` examples in
this directory as a running reference.

---

## Table of Contents

1. [Background](#background)
2. [Why O_DIRECT?](#why-o_direct)
3. [Linux AIO (libaio)](#linux-aio-libaio)
   - [Core Concepts](#libaio-core-concepts)
   - [API Reference](#libaio-api-reference)
   - [Walkthrough: csvvalid_aio.c](#walkthrough-csvvalid_aioc)
   - [Limitations](#libaio-limitations)
4. [io_uring (liburing)](#io_uring-liburing)
   - [Core Concepts](#io_uring-core-concepts)
   - [API Reference](#io_uring-api-reference)
   - [Walkthrough: csvvalid_uring.c](#walkthrough-csvvalid_uringc)
5. [The Double-Buffer Pattern](#the-double-buffer-pattern)
6. [epoll and Event Loops](#epoll-and-event-loops)
   - [What epoll Does](#what-epoll-does)
   - [Why epoll Fails with Regular Files](#why-epoll-fails-with-regular-files)
   - [eventfd: The Bridge](#eventfd-the-bridge)
   - [epoll API Reference](#epoll-api-reference)
   - [libaio + eventfd + epoll](#libaio--eventfd--epoll)
   - [io_uring + eventfd + epoll](#io_uring--eventfd--epoll)
   - [A Generic Event Loop Structure](#a-generic-event-loop-structure)
   - [Concurrent Multi-File Validation](#concurrent-multi-file-validation)
   - [Edge-Triggered vs Level-Triggered](#edge-triggered-vs-level-triggered)
7. [Building and Testing](#building-and-testing)
8. [Comparison](#comparison)
9. [Further Reading](#further-reading)

---

## Background

On Linux, regular files (as opposed to sockets and pipes) are **always reported
as ready** by `select`, `poll`, and `epoll`.  The kernel considers them
unconditionally readable.  This means:

- Setting `O_NONBLOCK` on a regular file has no effect — `read()` will still
  block if the page cache needs to be filled from disk.
- `epoll` is useless for overlapping disk I/O with computation on regular files.

To get truly non-blocking reads from disk you need one of two kernel interfaces:

| Interface | Kernel version | Header | Link library |
|-----------|---------------|--------|--------------|
| Linux AIO | 2.5 (2002)    | `<libaio.h>` | `-laio` |
| io_uring  | 5.1 (2019)    | `<liburing.h>` | `-luring` |

Both interfaces let you *submit* a read request and *later collect* the result,
so your CPU can do other work (like parsing) in between.

---

## Why O_DIRECT?

Even with these async interfaces, reads on regular files are **not actually
asynchronous unless you use `O_DIRECT`**.

Without `O_DIRECT`, the kernel checks whether the data is already in the page
cache.  If it is, the read completes synchronously inline — even for libaio and
io_uring.  Your `io_submit` / `io_uring_submit` call returns immediately, but
the data was already there; no real async work happened.

`O_DIRECT` bypasses the page cache entirely and talks to the block device
directly.  The kernel is then forced to issue real async I/O.

**Constraints imposed by O_DIRECT:**

| Requirement | Typical value | How to satisfy |
|-------------|---------------|----------------|
| Buffer address alignment | 4096 bytes | `posix_memalign(&buf, 4096, size)` |
| File offset alignment | 512 or 4096 bytes | Use `pread` with aligned offsets |
| Request size | Multiple of logical block size (512 or 4096) | Round `BUF_SIZE` up to a multiple of 4096 |

If any constraint is violated, `open()` succeeds but `read()` returns `EINVAL`.

---

## Linux AIO (libaio)

### libaio Core Concepts

Linux AIO organizes I/O around three objects:

**`io_context_t`** — an opaque kernel context that holds a submission queue.
You create one with `io_setup()` and destroy it with `io_destroy()`.  The
`maxevents` argument controls how many operations can be in flight at once.

**`struct iocb`** — an I/O Control Block.  One `iocb` describes one async
operation (read, write, fsync, etc.).  You fill it in with a helper like
`io_prep_pread()`, then hand a pointer to `io_submit()`.

**`struct io_event`** — the completion record.  When a submitted operation
finishes, the kernel places an `io_event` into the context's completion queue.
You collect it with `io_getevents()`.

The lifecycle of one async read:

```
io_setup(depth, &ctx)
  │
  ├─ io_prep_pread(&iocb, fd, buf, count, offset)   ← fill in the iocb
  │
  ├─ io_submit(ctx, 1, &iocbp)                       ← hand it to the kernel
  │
  │  [kernel reads from disk; your code does other work here]
  │
  ├─ io_getevents(ctx, 1, 1, &event, NULL)           ← block until done
  │    event.res = bytes read (or -errno on error)
  │
io_destroy(ctx)
```

### libaio API Reference

```c
#include <libaio.h>

/* Create a context that can hold up to maxevents in-flight operations.
 * ctx must be zero-initialized before the call. */
int io_setup(unsigned maxevents, io_context_t *ctx);

/* Destroy the context, cancelling any in-flight operations. */
int io_destroy(io_context_t ctx);

/* Fill in an iocb for a positional read (like pread). */
void io_prep_pread(struct iocb *iocb, int fd,
                   void *buf, size_t count, long long offset);

/* Submit nr iocbs to the kernel. Returns the number actually submitted,
 * or a negative errno. */
int io_submit(io_context_t ctx, long nr, struct iocb **iocbpp);

/* Wait for at least min_nr completions (up to nr).
 * timeout == NULL means wait forever.
 * Returns the number of events collected, or a negative errno. */
int io_getevents(io_context_t ctx, long min_nr, long nr,
                 struct io_event *events, struct timespec *timeout);
```

The `struct io_event` fields you care about:

```c
struct io_event {
    __u64  data;   /* user data from the iocb (iocb->data), for correlation */
    __u64  obj;    /* pointer to the iocb that completed */
    __s64  res;    /* result: bytes transferred, or -errno on error */
    __s64  res2;   /* secondary result (usually 0) */
};
```

### Walkthrough: csvvalid_aio.c

#### Setup

```c
io_context_t ctx = 0;          /* must be zero-initialized */
io_setup(1, &ctx);             /* queue depth 1: one read in flight at a time */

posix_memalign(&bufs[0], 4096, BUF_SIZE);   /* two aligned buffers */
posix_memalign(&bufs[1], 4096, BUF_SIZE);
```

Queue depth 1 is sufficient here because we only ever have one outstanding read
per file.  A deeper queue would let you pipeline reads for multiple files
simultaneously.

#### Submitting the first read

```c
io_prep_pread(&iocb, fd, bufs[cur], BUF_SIZE, off);
off += BUF_SIZE;
io_submit(ctx, 1, &iocbp);
```

`io_prep_pread` uses `pread` semantics (positional read), so we track `off`
manually.  This means no `lseek` calls and the file position is irrelevant.

#### The double-buffer loop

```c
for (;;) {
    io_getevents(ctx, 1, 1, &event, NULL);   /* wait for in-flight read */
    n_read = (long)event.res;
    if (n_read <= 0) break;

    if (n_read == BUF_SIZE) {
        /* Submit next read before parsing — this is the overlap */
        io_prep_pread(&iocb, fd, bufs[next], BUF_SIZE, off);
        off += BUF_SIZE;
        io_submit(ctx, 1, &iocbp);
        pending = 1;
    }

    csv_parse(p, bufs[cur], n_read, ...);    /* parse while disk is reading */

    tmp = cur; cur = next; next = tmp;       /* swap buffers */
}
```

The critical ordering is: **submit next read, then parse, then wait**.  This
lets the disk read and the CPU parse at the same time.

#### Cleanup

```c
io_destroy(ctx);   /* cancels in-flight ops, frees kernel resources */
free(bufs[0]);
free(bufs[1]);
close(fd);
```

`io_destroy` is safe to call with an in-flight operation (e.g. after a parse
error).  The kernel will cancel it.

### libaio Limitations

- **`O_DIRECT` required** for true async behavior (see above).
- **No support for sockets, pipes, or `fsync`** in the kernel implementation
  (only block device reads/writes are truly async).
- **Glibc POSIX AIO** (`aio_read` from `<aio.h>`) is a different, unrelated
  interface that uses threads internally — do not confuse them.
- The interface is essentially frozen.  No new features have been added since
  ~2010.  New code should prefer io_uring.

---

## io_uring (liburing)

### io_uring Core Concepts

io_uring uses two **lock-free ring buffers** shared between user space and the
kernel via `mmap`.  No syscall is required to check for completions, and
submissions can be batched into a single syscall.

**Submission Queue (SQ)** — user space writes *Submission Queue Entries* (SQEs)
here to request operations.  The kernel consumes them asynchronously.

**Completion Queue (CQ)** — the kernel writes *Completion Queue Entries* (CQEs)
here when operations finish.  User space polls or blocks on this ring.

**`struct io_uring`** — the liburing handle that wraps both rings and the file
descriptors needed to interact with the kernel.

The lifecycle of one async read:

```
io_uring_queue_init(depth, &ring, flags)
  │
  ├─ sqe = io_uring_get_sqe(&ring)                  ← reserve a slot in the SQ
  ├─ io_uring_prep_read(sqe, fd, buf, count, offset) ← describe the operation
  ├─ io_uring_submit(&ring)                          ← flush SQ to the kernel
  │
  │  [kernel reads from disk; your code does other work here]
  │
  ├─ io_uring_wait_cqe(&ring, &cqe)                 ← block until one CQE arrives
  │    cqe->res = bytes read (or -errno on error)
  ├─ io_uring_cqe_seen(&ring, cqe)                  ← advance CQ consumer pointer
  │
io_uring_queue_exit(&ring)
```

### io_uring API Reference

```c
#include <liburing.h>

/* Allocate and mmap the submission and completion rings.
 * entries: power-of-two queue depth.
 * flags: 0 for defaults; IORING_SETUP_SQPOLL enables kernel-side polling
 *        (eliminates io_uring_submit() syscall at the cost of a kernel thread). */
int io_uring_queue_init(unsigned entries, struct io_uring *ring, unsigned flags);

/* Release all ring resources. Drains in-flight operations first. */
void io_uring_queue_exit(struct io_uring *ring);

/* Reserve the next available SQE slot. Returns NULL if the ring is full. */
struct io_uring_sqe *io_uring_get_sqe(struct io_uring *ring);

/* Prepare a positional read (pread semantics) into an SQE. */
void io_uring_prep_read(struct io_uring_sqe *sqe, int fd,
                        void *buf, unsigned nbytes, __u64 offset);

/* Flush all pending SQEs to the kernel. Returns number submitted or -errno. */
int io_uring_submit(struct io_uring *ring);

/* Block until at least one CQE is available, then set *cqe_ptr to it. */
int io_uring_wait_cqe(struct io_uring *ring, struct io_uring_cqe **cqe_ptr);

/* Mark a CQE as consumed, advancing the CQ head.
 * MUST be called after processing each CQE, or the ring fills up. */
void io_uring_cqe_seen(struct io_uring *ring, struct io_uring_cqe *cqe);
```

The `struct io_uring_cqe` fields you care about:

```c
struct io_uring_cqe {
    __u64  user_data;  /* copied from the SQE's user_data field; use for correlation */
    __s32  res;        /* result: bytes transferred, or -errno on error */
    __u32  flags;      /* CQE flags (IORING_CQE_F_MORE, etc.) */
};
```

#### Correlating completions with submissions via `user_data`

When you have multiple operations in flight (e.g. reading several files at once),
you need to know which completion corresponds to which buffer:

```c
sqe = io_uring_get_sqe(&ring);
io_uring_prep_read(sqe, fd, bufs[cur], BUF_SIZE, off);
io_uring_sqe_set_data(sqe, (void *)(uintptr_t)cur);   /* tag with buffer index */

/* later... */
io_uring_wait_cqe(&ring, &cqe);
int which = (int)(uintptr_t)io_uring_cqe_get_data(cqe);
io_uring_cqe_seen(&ring, cqe);
/* now process bufs[which] */
```

The `csvvalid_uring.c` example only ever has one read in flight at a time so it
skips this, but it becomes essential if you pipeline reads for multiple files.

### Walkthrough: csvvalid_uring.c

#### Setup

```c
struct io_uring ring;
io_uring_queue_init(4, &ring, 0);    /* ring depth 4; 2 would suffice here */

posix_memalign(&bufs[0], 4096, BUF_SIZE);
posix_memalign(&bufs[1], 4096, BUF_SIZE);
```

#### Submitting the first read

```c
sqe = io_uring_get_sqe(&ring);
io_uring_prep_read(sqe, fd, bufs[cur], BUF_SIZE, off);
off += BUF_SIZE;
io_uring_submit(&ring);
```

Note: `io_uring_get_sqe` returns `NULL` if the submission queue is full.  In
production code, check for this.  It cannot happen here since depth is 4 and we
have at most one pending submission.

#### The double-buffer loop

```c
for (;;) {
    io_uring_wait_cqe(&ring, &cqe);          /* block until completion */
    n_read = cqe->res;
    io_uring_cqe_seen(&ring, cqe);           /* must call this before next wait */

    if (n_read <= 0) break;

    if (n_read == BUF_SIZE) {
        sqe = io_uring_get_sqe(&ring);
        io_uring_prep_read(sqe, fd, bufs[next], BUF_SIZE, off);
        off += BUF_SIZE;
        io_uring_submit(&ring);
        pending = 1;
    }

    csv_parse(p, bufs[cur], n_read, ...);

    tmp = cur; cur = next; next = tmp;
}
```

The structure is identical to the libaio version.  The difference is in the
underlying mechanics: libaio uses syscalls per operation; io_uring writes to a
shared memory ring and batches the syscall.

#### A common mistake: forgetting `io_uring_cqe_seen`

If you read a CQE but forget to call `io_uring_cqe_seen`, the completion queue
head does not advance.  The next `io_uring_wait_cqe` returns the same CQE
again, and eventually the CQ fills and new completions are dropped silently.
Always call `io_uring_cqe_seen` immediately after processing each CQE.

#### Cleanup

```c
io_uring_queue_exit(&ring);   /* drains in-flight ops, unmaps rings */
free(bufs[0]);
free(bufs[1]);
close(fd);
```

---

## The Double-Buffer Pattern

Both examples use the same fundamental pattern.  Two buffers alternate roles
each iteration:

```
Iteration 1:
  bufs[0]: [  kernel filling  ]      submitted before loop
  bufs[1]: [  empty           ]

  → wait for bufs[0] to complete (n bytes)
  → submit read into bufs[1]          ← disk now working on bufs[1]
  → parse bufs[0]                     ← CPU works while disk reads
  → swap: cur=1, next=0

Iteration 2:
  bufs[1]: [  kernel filling  ]      submitted in iteration 1
  bufs[0]: [  just parsed     ]      available for reuse

  → wait for bufs[1] to complete
  → submit read into bufs[0]
  → parse bufs[1]
  → swap: cur=0, next=1

... and so on
```

The overlap only helps if parsing takes longer than the read.  For small or
cached files, both operations complete so fast that the benefit is immeasurable.
The pattern pays off on large files read from a cold disk, or when the parser
itself is expensive (complex transforms, allocations, etc.).

---

## Building and Testing

### Install dependencies

```sh
sudo apt install libaio-dev liburing-dev   # Debian/Ubuntu
sudo dnf install libaio-devel liburing-devel  # Fedora/RHEL
```

### Build

```sh
# From the libcsv root directory (where libcsv.c and csv.h live):

gcc -O2 -Wall -I. -o csvvalid_aio  examples/csvvalid_aio.c  libcsv.c -laio
gcc -O2 -Wall -I. -o csvvalid_uring examples/csvvalid_uring.c libcsv.c -luring
```

Or, if libcsv is installed system-wide:

```sh
gcc -O2 -o csvvalid_aio  examples/csvvalid_aio.c  -lcsv -laio
gcc -O2 -o csvvalid_uring examples/csvvalid_uring.c -lcsv -luring
```

### Generate a test file

```sh
# ~64 MB of CSV data — large enough to see cold-cache effects
python3 -c "
import random, string
print('id,name,value')
for i in range(1_000_000):
    name = ''.join(random.choices(string.ascii_lowercase, k=8))
    print(f'{i},{name},{random.random():.6f}')
" > test_large.csv
```

### Compare timing

```sh
# Drop the page cache first so reads come from disk (requires root):
sudo sh -c 'echo 3 > /proc/sys/vm/drop_caches'

time ./csvvalid          test_large.csv
time ./csvvalid_aio      test_large.csv
time ./csvvalid_uring    test_large.csv
```

For a warm-cache comparison (testing parsing overhead only):

```sh
# Run twice; second run uses cached pages:
./csvvalid_aio test_large.csv && time ./csvvalid_aio test_large.csv
```

---

## Comparison

| | libaio | io_uring |
|--|--------|----------|
| **Kernel version** | 2.5+ | 5.1+ |
| **Syscall per operation** | `io_submit` + `io_getevents` | `io_uring_submit` (batched) |
| **Zero-copy path** | No | Yes (registered buffers) |
| **Supports regular files** | Yes (with `O_DIRECT`) | Yes (with or without `O_DIRECT`) |
| **Supports sockets/pipes** | No | Yes |
| **Supports `fsync`** | Partially | Yes |
| **Active development** | Frozen | Active |
| **Link flag** | `-laio` | `-luring` |
| **Complexity** | Low | Medium (more features) |

**When to choose libaio:** you need to support kernels older than 5.1, or you
want the simplest possible interface for block-device reads only.

**When to choose io_uring:** kernels 5.1+, you want lower per-operation
overhead, you need to mix file I/O with network I/O, or you want to use
advanced features (registered buffers, fixed files, multi-shot reads,
`IORING_SETUP_SQPOLL`).

---

## Further Reading

### Linux AIO

- **Man pages:**
  - [`io_setup(2)`](https://man7.org/linux/man-pages/man2/io_setup.2.html)
  - [`io_submit(2)`](https://man7.org/linux/man-pages/man2/io_submit.2.html)
  - [`io_getevents(2)`](https://man7.org/linux/man-pages/man2/io_getevents.2.html)
  - [`io_destroy(2)`](https://man7.org/linux/man-pages/man2/io_destroy.2.html)
- **`open(2)` — `O_DIRECT` section:**
  [`man7.org/linux/man-pages/man2/open.2.html`](https://man7.org/linux/man-pages/man2/open.2.html)

### io_uring

- **liburing repository and examples:**
  [`github.com/axboe/liburing`](https://github.com/axboe/liburing)
  — includes `examples/` and `test/` directories with progressively complex usage.

- **Jens Axboe's io_uring whitepaper** (the definitive design document):
  [`kernel.dk/io_uring.pdf`](https://kernel.dk/io_uring.pdf)

- **Man pages:**
  - [`io_uring(7)`](https://man7.org/linux/man-pages/man7/io_uring.7.html) — overview
  - [`io_uring_enter(2)`](https://man7.org/linux/man-pages/man2/io_uring_enter.2.html) — what `io_uring_submit` calls under the hood
  - [`io_uring_setup(2)`](https://man7.org/linux/man-pages/man2/io_uring_setup.2.html)

- **Lord of the io_uring** — step-by-step tutorial series covering the API
  from scratch through advanced features:
  [`unixism.net/loti`](https://unixism.net/loti/)

### General async I/O background

- **`posix_memalign(3)`** (aligned allocation):
  [`man7.org/linux/man-pages/man3/posix_memalign.3.html`](https://man7.org/linux/man-pages/man3/posix_memalign.3.html)
- **`pread(2)`** (positional read, the syscall both interfaces wrap):
  [`man7.org/linux/man-pages/man2/pread.2.html`](https://man7.org/linux/man-pages/man2/pread.2.html)
