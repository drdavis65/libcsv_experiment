# Branch-Oriented Thread Specialization and Adaptive Dispatch

Notes from a design discussion on compiler transformations for parallel execution.

---

## Q1: In branch-heavy code, is there opportunity to spread branch patterns amongst threads and dispatch data to the relevant branch thread?

Yes, and this is one of the more underexplored areas at the intersection of compiler
theory and parallel execution. What you're describing has a precise name in the
literature — **branch-oriented thread specialization** — and it connects to several
distinct ideas depending on what the dependency structure looks like.

### The Core Insight

In a branch-heavy loop, the hardware branch predictor is fighting the entropy of the
data. Every misprediction flushes the pipeline (~15–20 cycles on modern x86). The
standard compiler response is loop unswitching, predication, or profile-guided layout
— all single-threaded. The parallel version of this is:

```
Sequential:
  for each item:
    if condition_A(item): do_A(item)
    elif condition_B(item): do_B(item)
    elif condition_C(item): do_C(item)

Transformed:
  router thread:
    for each item:
      switch classify(item):
        A → queue_A.push(item)
        B → queue_B.push(item)
        C → queue_C.push(item)

  thread_A: while item = queue_A.pop(): do_A(item)
  thread_B: while item = queue_B.pop(): do_B(item)
  thread_C: while item = queue_C.pop(): do_C(item)
```

Each specialist thread now executes a **straight-line hot path** with no divergent
branches. The branch predictor in each thread sees the same branch outcome every time
— a trivially predictable pattern. The instruction cache for each thread loads only
the code relevant to that path.

### When the Condition Can Be Separated from the Work

The transformation is clean when `classify(item)` is **cheaper than and independent
of** `do_X(item)`. This is true more often than it appears:

**DFA-based parsers (lexers, protocol decoders):** Each state transition is a branch
on the current byte. The transition function `next_state = table[state][byte]` is a
pure table lookup — you can run it on a router thread to batch-classify input, then
dispatch character sequences to state-specialized threads. This is essentially what
SIMD-accelerated parsers like simdjson do within a single thread; threading extends
it across cores.

**Type-tagged dispatch (databases, dynamic languages):** If every value carries a
type tag — integers, strings, nulls, blobs — a router can inspect the tag word and
dispatch tuples to type-specialized aggregation threads. Each thread's inner loop has
no type checks at all.

**Multi-format ingestion:** A pipeline reading mixed JSON/CSV/binary records can
classify by magic bytes at the router and dispatch to a parser thread specialized per
format, each with a completely distinct and internally-predictable control flow.

**Network packet processing:** Classify by protocol header, dispatch to per-protocol
threads. Each thread's branch predictor sees a consistent pattern because it only
receives packets of one type.

### When It Gets Hard: State-Carrying Branches

The transformation breaks down when the branch condition depends on **accumulated
state** that spans items. In the CSV parser, for example:

```c
if (parser->in_quoted_field) {
    // quote-escape path
} else {
    // normal path
}
```

`in_quoted_field` is state carried from previous bytes. A router can't evaluate this
without running the parser itself — the condition is not separable from the work. The
dependency graph has a loop-carried edge that blocks the dispatch.

Two compiler strategies for this case:

1. **State cloning:** Run multiple copies of the parser, one per thread, on disjoint
   chunks. Requires identifying a "resynchronization point" where parser state is
   known (e.g., a line boundary, a record boundary). Then the outer loop (over
   records) becomes parallel-for even if the inner loop (over bytes within a record)
   is sequential.

2. **Speculative dispatch:** Route based on a *prediction* of which branch the item
   will take, run it speculatively, and roll back on misprediction. This is
   hardware-level thinking (similar to how out-of-order CPUs handle this) but
   implementable in software with a commit queue. The cost of rollback has to be less
   than the cost of serialization.

### The Entropy Argument Precisely

The benefit of specialization scales with the **mutual information between the branch
outcome and the data item's identity**. Three regimes:

| Branch entropy | Hardware predictor | Thread specialization |
|---|---|---|
| Low (>95% one way) | Already fast; predictor nails it | Overhead not worth it |
| Medium (60–80% one way) | Frequent mispredict; ~15–20 cycles lost per item | Routing pays off; specialist thread is 100% predictable |
| High (near 50/50, data-dependent) | Predictor fails; high mispredict rate | Routing itself may be unpredictable — need a branch-free classify |

The medium-entropy case is the sweet spot. The high-entropy case requires the
classify function to be **branch-free** — typically a lookup table or arithmetic —
otherwise you've just moved the unpredictable branch from the worker to the router.

### Connection to Existing Compiler Work

| Technique | Relationship |
|---|---|
| **DSWP** | Decouples loop stages; this extends it to branch outcomes as a dispatch dimension |
| **Loop unswitching** | Moves an invariant branch outside a loop; specialization generalizes this to data-variant branches by multiplying threads |
| **Warp specialization (CUDA)** | GPU analog — NVIDIA's Hopper hardware explicitly supports warp specialization where different warps run producer/consumer roles |
| **Superoptimization / e-graphs** | Could identify when a branch tree is equivalent to a table dispatch, enabling the transformation |
| **Actor model / dataflow machines** | Branch-specialized threads are essentially actors that only accept one message type; the router is the dispatcher |
| **Polymorphic inline caches (V8, etc.)** | JIT analog — cache the specialized code path per observed type; threading generalizes this to parallel specialization |

### What the Compiler Analysis Needs

For this transformation to be automatic, a compiler needs:

1. **Branch classification:** Identify branches whose condition can be evaluated before
   the body executes (i.e., no loop-carried dependency through the condition).

2. **Entropy estimation:** Profile-guided data to determine whether the branch is high
   enough entropy to justify routing overhead. Static analysis can't determine this —
   it requires PGO or runtime feedback.

3. **Cost model for routing:** The lock-free queue enqueue/dequeue cost (~10–40 ns on
   modern hardware) sets the minimum granularity of work per dispatch. If `do_A(item)`
   takes 5 ns, the routing overhead is more expensive than the branch mispredict it
   avoids.

4. **Resynchronization analysis:** For state-carrying branches, identify points in the
   input stream where state can be reset or inferred, enabling the state-cloning
   strategy.

5. **Load balancing:** If branch A is taken 90% of the time, thread_A is the
   bottleneck. The compiler needs to either replicate thread_A or recognize that the
   imbalance makes specialization unprofitable.

The most tractable entry point for a real implementation is **type-tagged dispatch**
— it's the case where the condition is provably independent of accumulated state, the
tag width is small (making branch-free classify easy), and the per-item work is large
enough to amortize queue overhead. That's why database engines and dynamic language
runtimes are the natural first targets.

---

## Q2: Perhaps some dynamic analysis across a variety of inputs could identify specifically taken paths and set parallel threads for these? Then have the backup default path as well.

Yes, and this closes the loop into something that looks very much like a **trace JIT
compiler** extended to parallel dispatch — which is a genuinely novel combination.

### The System in Three Phases

#### Phase 1: Profiling Run (Path Mining)

During a profiling run over representative inputs, instrument every conditional branch
to record its outcome sequence. You don't want per-branch histograms — you want
**path signatures**: the joint outcome of a correlated set of branches within a hot
region.

```
Input A:  branch1=T, branch2=F, branch3=F  → path 0b100 → 10,000 observations
Input B:  branch1=T, branch2=T, branch3=F  → path 0b110 →  2,000 observations
Input C:  branch1=F, branch2=F, branch3=F  → path 0b000 →    500 observations
Input D:  all other combinations                          →    200 observations
```

You mine for the **minimum set of paths that covers a target percentage** (e.g., 95%)
of observed executions. This is a set cover problem on the empirical distribution —
greedy coverage works well in practice since path distributions are usually heavily
skewed (Zipfian). The data structure for this is a **trie over branch outcome
sequences**, pruned at a coverage threshold.

The key insight is that you do not need to enumerate all 2^N paths — you only need
the ones that actually appear. For most real programs, even branch-heavy ones, the
number of *observed* distinct hot paths is small (often fewer than 10 cover 90%+ of
executions). This is the same empirical fact that makes trace JIT compilation viable.

#### Phase 2: Specialization and Code Generation

For each hot path identified in phase 1, generate a **specialized function** where
every branch in that path is replaced by its observed outcome — effectively
constant-folding the branch predicates:

```c
// Original:
void process(item_t *x) {
    if (x->type == QUOTED)   { ... }   // branch1
    if (x->flags & ESCAPED)  { ... }   // branch2
    if (x->term == NEWLINE)  { ... }   // branch3
}

// Specialized for path 0b100 (type=QUOTED, not ESCAPED, not NEWLINE):
void process_path_100(item_t *x) {
    // branch1 body inlined, branches 2 & 3 elided entirely
    // optimizer now sees straight-line code: can eliminate dead loads,
    // improve register allocation, remove null checks, vectorize inner loops
}
```

The compiler also generates a **routing function** — a decision tree over the
cheapest available predicates that distinguish hot paths from each other and from the
default:

```c
int classify(item_t *x) {
    if (x->type == QUOTED)   return PATH_100;
    if (x->term == NEWLINE)  return PATH_000_NL;
    return PATH_DEFAULT;
}
```

The routing function ideally examines only information available *before* the work
begins — type tags, header bytes, length fields — not values computed during
processing.

#### Phase 3: Runtime Dispatch with Adaptive Feedback

```
                    ┌─────────────┐
  input stream ───► │   router    │ ──► queue_path_100 ──► thread_100
                    │  classify() │ ──► queue_path_110 ──► thread_110
                    │             │ ──► queue_default  ──► thread_default
                    └─────────────┘
                           │
                    ┌──────▼──────┐
                    │  profiler   │  (continuous monitoring)
                    │             │ ──► spin up new specialist if path crosses threshold
                    └─────────────┘
```

The **default thread** is just the original unspecialized code. It handles everything
the profiler has not seen, and it handles novel inputs correctly because it makes no
assumptions about branch outcomes. This is the correctness guarantee: the system
degrades gracefully to the original sequential behavior for any input.

### The Guard Problem

The routing function is an approximation. It uses cheap predicates to predict which
path an item will take, but it can be wrong — particularly during a distribution
shift. This is where the **guard** concept from JIT compilers is critical.

Each specialized thread needs guards at the points where it diverged from the
original:

```c
void process_path_100(item_t *x) {
    // guard: verify our routing assumption before doing work
    if (__builtin_expect(x->flags & ESCAPED, 0)) {
        // routing was wrong; hand off to default
        queue_push(&queue_default, x);
        return;
    }
    // ... specialized hot path ...
}
```

Guard failures are the mechanism by which the system handles distribution shift
correctly. The profiler monitors guard failure rates — a specialist whose failure rate
crosses a threshold either gets its routing condition tightened or gets retired back
to the default.

This is exactly the guard/deoptimization mechanism that V8, LuaJIT, and PyPy use,
extended to a multi-threaded dispatch model.

### What the Dynamic Analysis Must Collect

| Signal | Why needed |
|---|---|
| **Per-path frequency** | Identify which paths to specialize |
| **Branch correlation structure** | Avoid specializing branches that are independent (they multiply unnecessarily) |
| **Path length distribution** | Determines granularity — a path spanning 2 branches differs from one spanning 20 |
| **Guard failure rate per specialist** | Triggers routing tightening or specialist retirement |
| **Queue depth over time** | Identifies load imbalance — if path_100's queue is always full, replicate thread_100 |
| **Work duration per path** | Sets the minimum granularity — routing overhead must be less than work duration |

The **branch correlation structure** is especially important and often missed. Two
branches that are perfectly correlated (outcome of branch2 is always determined by
outcome of branch1) should be treated as a single combined predicate, not two
independent specialization dimensions. A compiler can identify this statistically from
profiling data using mutual information:

```
I(branch1 ; branch2) = H(branch2) - H(branch2 | branch1)
```

High mutual information → branches are correlated → specialize jointly.
Near-zero mutual information → branches are independent → specialize separately
(don't cross-product them).

### The Adaptation Problem

The hardest part of the online version is deciding **when to add, split, or retire
specialists**:

- **Add:** a path not previously seen crosses a frequency threshold in a rolling window
- **Split:** a specialist's input distribution has diverged — it now sees two
  sub-paths with different performance characteristics
- **Retire:** a specialist's path has dropped below threshold; merge its queue back
  to default

The tricky case is **distribution shift** — if the input switches from one dominant
pattern to another (e.g., mostly-unquoted CSV to mostly-quoted CSV), the old
specialists become idle and new ones are needed. A rolling window with exponential
decay on path frequency handles slow drift; a sudden shift requires a faster
adaptation trigger (e.g., a burst of guard failures).

Thread creation/destruction overhead makes fine-grained adaptation expensive. The
practical solution is a **fixed-size thread pool with reassignable roles**: threads
don't exit, they just pick up a new specialization. The specialization is a function
pointer plus a set of expected branch outcomes — swapping it is cheap.

### Where This Sits in the Research Landscape

The individual pieces all exist; the combination is new:

| Component | Existing work |
|---|---|
| Path profiling | Ball-Larus path profiling (1996) — efficient instrumentation for counting path frequencies |
| Hot path specialization | Trace JIT (TraceMonkey, LuaJIT) — compile and optimize hot traces |
| Guard / deoptimization | V8, PyPy — fall back to interpreter on guard failure |
| Thread dispatch | Actor model, Go channels, disruptor pattern |
| Adaptive thread roles | Work stealing (Cilk, Java ForkJoin) — but for compute, not specialization |
| Branch correlation analysis | Profiling literature — mutual information between branches |

The novel contribution of combining them is: **using path profiling to drive thread
role assignment, with guards ensuring correctness across distribution shift, and a
default thread guaranteeing worst-case behavior matches the original sequential
program**.

The most tractable entry point for an implementation is a **fixed specialization**
(no online adaptation) driven by offline PGO data — essentially what GCC or LLVM
does today with `-fprofile-use`, but generating a multi-threaded dispatch structure
instead of a single reordered binary. Online adaptation can be layered on top once
the static version is working and the guard infrastructure exists.

---

## Summary of Key Ideas

```
Static analysis alone                  → loop unswitching, branch hints (existing)
+ PGO (offline profile)                → specialized code layout, inlining (existing)
+ parallel dispatch (this work)        → branch-specialized thread pool (novel)
+ guards + default fallback            → correctness across novel inputs (novel)
+ online adaptation                    → distribution-shift resilience (novel)
+ branch correlation mining            → avoids path explosion (analytical contribution)
```

The correctness foundation is the **default path**: the original unmodified sequential
code, always running, always correct, handling anything the specialization system
cannot classify. Specialization is a performance optimization layered on top of a
correct baseline — it can never produce a wrong answer, only a slower one if the
specialization is wrong or absent.
