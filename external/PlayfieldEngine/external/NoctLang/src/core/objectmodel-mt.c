/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * GC-Unified Object Model
 */

/*
 * [Technical Whitepaper]
 * 
 *   TL;DR
 *     - Read is RMW-free for both local and shared.
 *     - Write is RMW-free for local, and locked for shared.
 *     - Value mutation is in-place, structural mutation is copy-publish.
 *     - Readers never observe destructive structural mutation.
 *     - Shared promotion is guaranteed by a safepoint barrier.
 *     - Old structural generations remain valid until the next safepoint.
 *     - GC follows a safepoint barrier and reclaims old generations naturally.
 *     - Copy-publish is unified to young copying GC in a natural manner.
 * 
 *  ============================================================================
 *   A GC-unified VM-assisted Low-complexity Read-optimized Mutable Object Model
 *  ============================================================================
 * 
 *  ----------------------------------------------------------------------------
 *   Abstract
 *  ----------------------------------------------------------------------------
 * 
 *   Modern dynamic language runtimes suffer from significant synchronization
 *   overheads when mutable objects are accessed across multiple threads. Large
 *   speculative JIT runtimes often mitigate this cost using shape invalidation,
 *   dependency tracking, and deoptimization, but such techniques are too
 *   expensive for lightweight interpreters, baseline JITs, embedded scripting
 *   runtimes, and game engine VMs.
 * 
 *   This whitepaper presents a GC-unified, VM-assisted, read-optimized mutable
 *   object model for the Noct runtime. The key design is to separate ordinary
 *   in-place value mutation from structural topology changes such as resize,
 *   rehash, and storage expansion. Value updates are performed in place, while
 *   structural mutations are handled by copy-publish through newer forwarding.
 * 
 *   As a result, shared readers never observe destructive structural mutation
 *   and do not perform reader-side Read-Modify-Write operations, epoch
 *   registration, or hazard-pointer publication. Stale structural generations
 *   remain valid until the next VM safepoint, after which the existing GC
 *   machinery can reclaim them naturally. This shifts structural lifetime
 *   coordination from a standalone concurrent data-structure protocol into the
 *   VM's existing safepoint and garbage collection infrastructure.
 * 
 *   Experimental results in the Noct runtime show that multithreaded execution
 *   degrades by only X% compared to the single-threaded baseline under the
 *   evaluated workloads.
 * 
 *  ----------------------------------------------------------------------------
 *   Introduction
 *  ----------------------------------------------------------------------------
 * 
 *   Modern dynamic language runtimes commonly represent objects, arrays, and
 *   dictionaries as mutable storage. This is convenient for language semantics,
 *   but it becomes difficult to scale when the same objects are accessed by
 *   multiple threads. Property lookup, dictionary traversal, and field access
 *   are often short operations, so even small synchronization costs on the read
 *   path can become visible in real workloads.
 * 
 *   **The Mitigations and Their Trade-offs**
 * 
 *     This scalability problem is especially important for lightweight runtimes.
 *     Large language implementations commonly rely on a complex engineering pipeline
 *     to recover performance:
 *   
 *       - Speculative JIT compilation and shape specialization.
 * 
 *       - Heavyweight dependency invalidation and deoptimization cascades.
 * 
 *     While these techniques are powerful, they require a large runtime footprint
 *     and extensive compilation machinery. Consequently, they are not always a
 *     good fit for:
 *   
 *       - Lightweight interpreters and baseline JITs.
 * 
 *       - Embedded scripting systems and game engine VMs.
 * 
 *       - Portable, AOT-oriented runtimes.
 * 
 *   **The Noct Approach**
 * 
 *     Noct takes a different approach. Instead of optimizing mutable object access
 *     through speculative compilation, it shifts the synchronization boundary of
 *     the object model itself by establishing two core invariants:
 * 
 *       1. Separation of Mutation Paths
 * 
 *          - Value Mutation: Any update that keeps the current storage layout
 *            intact. This covers both overwriting an existing slot and inserting
 *            a new entry into spare capacity. Both are performed in place on the
 *            current structural generation; no new generation is created.
 * 
 *          - Structural Mutation: An update that changes the layout itself —
 *            array resize, hash-table capacity expansion, or rehash. Only these
 *            layout-changing operations create a new structural generation and
 *            publish it through the storage's `newer` forwarding field.
 * 
 *       2. Safe Topology Invariance
 * 
 *           - Readers may observe an old structural generation, but that
 * 	    generation is never destructively modified while it may still be
 * 	    read.
 * 
 *           - Writers may update values in place, but they do not resize or
 * 	    expand the storage currently visible to readers.
 * 
 *   **VM-GC Infrastructure Integration**
 * 
 *     As a result of these invariants, the read path does not need to
 *     participate in a standalone, reader-side reclamation protocol for
 *     structural storage. Instead, the lifetime of obsolete structural
 *     generations is coordinated naturally by reusing the VM's existing global
 *     safepoint infrastructure:
 *   
 *       - Generation Lifespan: A structural generation superseded before a
 *         safepoint remains valid until that safepoint boundary.
 * 
 *       - Natural Reclamation: The garbage collector reclaims old generations safely
 *         after all managed threads have crossed the safepoint boundary.
 * 
 *   The ultimate goal of this work is not to provide a universal lock-free or
 *   wait-free data structure. The goal is to provide a small, portable, and
 *   VM-integrated object model that removes reader-side RMW operations from
 *   shared read paths while fully preserving mutable language semantics.
 * 
 *  ----------------------------------------------------------------------------
 *   Design Goals
 *  ----------------------------------------------------------------------------
 * 
 *   The primary goal of this object model is:
 * 
 *       "Reduce synchronization overhead on shared read paths while preserving
 *        a mutable object model."
 * 
 *   Dynamic language runtimes spend a vast majority of their execution cycles
 *   navigating internal collection structures:
 * 
 *       - dictionary access
 *       - property lookup
 *       - field read/write
 *       - hash table traversal
 * 
 *   In multithreaded environments, protecting these frequent operations with
 *   traditional synchronization quickly becomes the ultimate scalability
 *   bottleneck.
 * 
 *   To eliminate this bottleneck, the Noct object model targets the following
 *   features:
 * 
 *       - RMW-Free Shared Reads: Shared reads must not perform any atomic
 *         Read-Modify-Write operations.
 * 
 *       - Low Implementation Complexity: Avoid speculative JIT pipelines,
 *         complex shape tracking, or deoptimization cascades.
 * 
 *       - Target Portability: The core model must remain highly portable across
 *         everything from modern 64-bit multi-core servers to lightweight
 *         embedded systems and legacy architectures.
 * 
 *   Many concurrent data structures mitigate writer-writer conflicts but fail to
 *   alleviate reader-writer or reader-reader contention without forcing readers to
 *   participate in explicit coordination, such as:
 * 
 *       - CAS/RMW operations
 *       - epoch enter/leave
 *       - hazard pointer registration
 *       - reader tracking
 *       - version validation
 * 
 *   These costs are especially destructive for read-mostly workloads, which
 *   represent the typical pattern for property lookups and field accesses in
 *   scripting runtimes. Noct explicitly aims to reduce the cost of these shared
 *   reads to that of a raw pointer dereference followed by a consistent value
 *   load.
 * 
 *  ----------------------------------------------------------------------------
 *   Key Idea
 *  ----------------------------------------------------------------------------
 * 
 *   The central idea of the Noct object model is the strict operational
 *   decoupling of object mutations:
 * 
 *       Separate:
 *           (1) In-place value mutation
 *           (2) Structural copy-publish mutation
 * 
 *   **1. In-Place Value Mutation**
 * 
 *     Normal dictionary or array element updates are treated as mutable,
 *     in-place writes. They modify the data slots directly within the current
 *     structural generation, without allocating a new one.
 * 
 *     Crucially, inserting a new dictionary key is also an in-place operation
 *     as long as the table still has spare capacity. The new entry is written
 *     into an empty slot of the current generation; no resize and no new
 *     generation are involved.
 * 
 *     To keep the insertion atomic for concurrent readers, the entry's `key.type`
 *     tag serves as a publication word: the writer fills in the slot and then
 *     stores `key.type` with release ordering as its final step. A reader treats
 *     the key pointer as valid only after it observes `key.type == STRING`; a
 *     reader that sees an uninitialized type tag treats the slot as empty, since
 *     the insertion is not yet visible to it.
 * 
 *     Because the layout shape is invariant during any value mutation, writers
 *     only need to synchronize with other concurrent writers, leaving readers
 *     unburdened.
 * 
 *     Insertion escalates into a Structural Mutation (resize / rehash) only
 *     when the table runs out of capacity or exceeds its load factor, as
 *     described next.
 * 
 *   **2. Structural Copy-Publish Mutation**
 * 
 *     Coarser, structural topology alterations — storage (re)allocation,
 *     array resizing, hash-table capacity expansion, and rehashing — are
 *     treated as macro-operations. Instead of mutating a live table in a way
 *     that could tear or invalidate active lookups, these operations allocate
 *     an independent, entirely new structural generation and publish it
 *     atomically.
 * 
 *     Publication uses a dedicated forwarding field. Every storage header
 *     carries a single `newer` pointer:
 * 
 *       - `newer` is null while the generation is current.
 *       - When the generation is superseded, the writer installs the successor
 *         generation into `newer` with a release store. A mutator writes
 *         the field once per generation, and only null -> successor.
 *       - While all threads are stopped, the GC writes the new address of
 *         the successor, or the address of a later one, into `newer`.
 *       - A reader resolves the current generation by loading `newer` with
 *         acquire ordering and following it when it is non-null.
 * 
 *     Because a mutator publishes `newer` only once, a reader never observes
 *     a partially constructed successor: it sees either null (and reads the
 *     current generation) or a fully published successor. Several expansions
 *     form a chain that a reader follows to its tail. An old generation in
 *     the tenure region stays there until the old collection, because the
 *     young collection does not look for the tenure slots that refer to it.
 *     Until then, every young collection makes its `newer` refer to the
 *     newest generation, so its chain has one step after a collection.
 * 
 *   This structural separation guarantees:
 * 
 *       Topology immutability
 *       +
 *       Value mutability
 * 
 *   at the same time, coexist harmoniously within the exact same managed object.
 * 
 *  ----------------------------------------------------------------------------
 *   Structural Copy-Publish
 *  ----------------------------------------------------------------------------
 * 
 *   Structural mutations never destructively modify the storage currently
 *   visible to readers.
 * 
 *   Readers may continue reading the old storage safely.
 * 
 *       "Readers never observe destructive structural mutation"
 * 
 *   This property allows shared reads to avoid reader-side RMW synchronization.
 * 
 *   When a structural shift is triggered, the runtime executes a non-destructive
 *   pipeline:
 * 
 *       1. Allocation: Allocate a distinct, new generation of structural storage.
 * 
 *       2. Copying: Copy old entries into the fresh layout while honoring GC rules.
 * 
 *       3. Rehashing: Rehash keys or map elements into their new slots.
 * 
 *       4. Publication: Atomically publish the new structure via the "newer"
 *          forwarding word.
 * 
 *   While this transition occurs, readers already traversing the old storage
 *   generation continue their lookups completely unaffected.
 * 
 *   Because readers never observe destructive structural mutation, they are
 *   entirely liberated from complex, reader-side RMW synchronization or state
 *   tracking.
 * 
 *   The extra allocation cost is heavily minimized by shifting the reclamation
 *   burden entirely onto the VM infrastructure.
 * 
 *  ----------------------------------------------------------------------------
 *   Shared Read Path
 *  ----------------------------------------------------------------------------
 * 
 *   Shared object reads in Noct are designed to be:
 * 
 *       - RMW-free
 * 
 *   On the read fast-path, readers do NOT:
 * 
 *       - Lock: Acquire or release heavyweight runtime locks.
 * 
 *       - Epochs: Explicitly record, increment, or modify concurrent epochs
 *         (e.g., EBR).
 * 
 *       - Hazard Pointers: Register or unregister hazard pointers to pin active
 *         layouts.
 * 
 *       - Dependency Tracking: Participate in speculative dependency tracking or
 *         deoptimization checks.
 * 
 *   Instead, a shared reader simply observes a topologically immutable
 *   generation and extracts the mutable value without RMW.
 * 
 *   **The Role of SeqLock Validation**
 * 
 *     In the current implementation, a dictionary-level sequence counter is
 *     used as a supplementary mechanism to detect and guard against torn
 *     reads. This is necessary solely because the runtime's core value type,
 *     `rt_value`, is represented as a two-machine-word structure (type tag and
 *     payload data) and cannot be read or stored as a single atomic operation
 *     across all target architectures.
 * 
 *     It is highly critical to note that **the SeqLock is an architectural
 *     artifact of the value size, not a requirement of the structural object
 *     model itself**. On hardware platforms or runtimes capable of storing
 *     values within a single naturally atomic word, this sequence validation
 *     step can be safely omitted without changing the core design.
 * 
 *  ----------------------------------------------------------------------------
 *   Shared Write Path
 *  ----------------------------------------------------------------------------
 * 
 *   Shared object writes use object-local writer locking. This is required to
 *   guarantee that there is no race write during expansion.
 * 
 *   However, normal value writes do NOT alter the storage topology or layout
 *   geometry. Because the underlying structural generation remains entirely
 *   stable during an in-place value update, readers do not require heavyweight
 *   synchronization with writers.
 * 
 *   Therefore:
 * 
 *       "Readers do not require a heavyweight synchronization with writers"
 * 
 *   At least, readers do not require RMW.
 * 
 *   Writers publish modified values using precise atomic store-release ordering
 *   rules. This ensures that any newly written pointers or data payloads are
 *   fully visible to concurrent threads before the write transaction is
 *   finalized, avoiding memory inconsistency without sacrificing reader
 *   performance.
 * 
 *  ----------------------------------------------------------------------------
 *   Safepoint-Assisted Synchronization
 *  ----------------------------------------------------------------------------
 * 
 *   The safepoint mechanism acts as a VM-wide synchronization boundary.
 * 
 *   Rather than designing a standalone concurrent data structure that requires
 *   complex thread-local tracking, Noct elegantly reuses the VM's existing
 *   global safepoint mechanism.
 * 
 *   This infrastructure, originally built to orchestrate Stop-The-World (STW)
 *   phases for garbage collection, is repurposed for three critical coordination
 *   boundaries:
 * 
 *       - Thread-Local to Shared Promotion: Ensuring that objects transitioned
 *         to the shared state are observed uniformly by all active threads.
 * 
 *       - Structural Lifetime Synchronization: Setting a deterministic boundary
 *         where old structural generations are guaranteed to be drained of all
 *         active readers.
 * 
 *       - Reclamation Boundary Coordination: Safely offloading the destruction
 *         of old tables to the GC.
 * 
 *   This approach is intentionally different from models such as:
 * 
 *       - RCU
 *       - EBR
 *       - hazard pointer systems
 * 
 *   RCU systems avoid reader locking but still force readers to actively
 *   signal their presence via epoch participation.
 * 
 *   Noct uses a technique called "VM-level Safepoint-based RCU". This completely
 *   eliminates reader-side epoch management by allowing the VM's global
 *   safepoint check to act as an implicit, zero-cost synchronization boundary
 *   for all running readers.
 * 
 *  ----------------------------------------------------------------------------
 *   Comparison with Existing Approaches
 *  ----------------------------------------------------------------------------
 * 
 *   **Biased Locking Revocation:** (Java HotSpot VM)
 * 
 *     HotSpot VM's Biased locking effectively eliminates synchronization costs
 *     as long as an object remains completely confined to its creator thread.
 * 
 *     However, once another thread attempts access, a revocation process occurs
 *     at a global safepoint, and the object permanently reverts to standard,
 *     locked synchronization paths.
 * 
 *     Noct extends this concept by:
 * 
 *       - Promoting objects to shared state
 *       - Coordinating structural mutation boundaries
 * 
 *     using the existing VM safepoint infrastructure.
 * 
 *     Noct promotes thread-local objects to shared state, but instead of
 *     returning to heavy locking, it shifts to our read-optimized, copy-publish
 *     model to maintain high performance.
 * 
 * 
 *   **RCU / EBR:**
 * 
 *     RCU-like systems avoid reader locking but still require reader-side
 *     epoch participation and reclamation coordination.
 * 
 *     More precisely, standard RCU and EBR frameworks achieve lock-free reads
 *     but shift the synchronization burden onto the reader via active epoch
 *     registration or memory fences.
 * 
 *     Noct uses a RCU variation, a technique called "VM-level Safepoint-based
 *     RCU." It avoids reader-side epoch tracking entirely by leveraging the
 *     pre-existing, obligatory safepoint checks that managed threads already
 *     execute for cooperative multitasking and GC.
 * 
 *   **Speculative Runtimes:** (e.g., TruffleRuby / V8)
 * 
 *     High-performance speculative JIT runtimes often rely on:
 * 
 *       - Assumptions on global object shapes and dependency graphs
 *       - Shape invalidation
 *       - Deoptimization
 * 
 *     to optimize shared reads. For example, when an object structure changes, a
 *     deoptimization cascade travels up the call stack to invalidate compiled
 *     methods.
 * 
 *     Noct intentionally avoids:
 * 
 *       - Speculative optimization
 * 
 *       - Dependency invalidation
 * 
 *       - Deoptimization cascades
 * 
 *     because these are extremely complex in compiler design.
 * 
 *     Noct prioritizes:
 * 
 *       - Smaller footprint and simpler runtime architecture suitable for
 *         embedded systems.
 * 
 *       - Deterministic execution.
 * 
 *       - Smaller latency.
 * 
 *  ----------------------------------------------------------------------------
 *   Young Copy GC Integration
 *  ----------------------------------------------------------------------------
 * 
 *   The structural copy-publish strategy is designed together with the GC
 *   architecture, rather than as a standalone concurrent hash table algorithm.
 *   It integrates seamlessly with a generational young copy GC.
 * 
 *   When a dictionary or array is expanded, its old structural generation is
 *   left completely intact for readers. No reader holds it across the next
 *   safepoint boundary, so the GC may drop it at any collection.
 * 
 *   When the old storage is young, the scavenging phase of the next young
 *   collection reclaims it without any extra overhead or manual reference
 *   counting. When it is in the tenure region, the old collection reclaims
 *   it. Until then the slots of other tenure objects may refer to it, and
 *   its `newer` link is a reference that the remember set tracks.
 * 
 *   By unifying structural copy-publish with the GC architecture, Noct avoids
 *   the classic memory fragmentation and tracking overhead that plagues
 *   standalone concurrent hash maps.
 * 
 *  ----------------------------------------------------------------------------
 *   Storage State Transitions
 *  ----------------------------------------------------------------------------
 * 
 *   To maintain deterministic paths, array and dictionary storage balances two
 *   orthogonal properties:
 * 
 *       (1) Ownership State: Dictates synchronization requirements
 * 
 *           Thread-Local
 *           vs.
 *           Shared
 * 
 *       (2) Structural Generation: Tracks topology mutations
 * 
 *           Current Storage
 *           vs.
 *           Old Stale Storage, superseded by newer forwarding
 * 
 *   These states are intentionally separated and kept completely independent.
 * 
 *   In-place value mutations — overwriting an existing slot, or inserting a
 *   new entry into spare capacity — update the data payload but never change
 *   the structural generation.
 * 
 *   Only geometric modifications such as resize, expansion, or rehash force a
 *   change in generation, ensuring that structural overhead is paid
 *   exclusively when the layout itself changes.
 * 
 *  ----------------------------------------------------------------------------
 *   Thread-Local Storage
 *  ----------------------------------------------------------------------------
 * 
 *   Every newly allocated array or dictionary begins life as a:
 * 
 *       - Thread-local storage
 * 
 *   While the array or dictionary is accessed only by its creator thread,
 *   the runtime bypasses all concurrent machinery via a high-speed fast path:
 * 
 *       - Reads entirely skip RMW or memory fences.
 * 
 *       - Writes skip the object-local write lock and require no RMW.
 * 
 *       - Layout expansion is handled directly by the creator thread without
 *         coordination.
 * 
 *   Each storage carries a `shared` flag that selects its access path. While the
 *   flag is clear (`!shared`), every access first compares the storage's `creator`
 *   field against the accessing thread's handle:
 * 
 *       - If they match, the access belongs to the creator and proceeds on the
 *         thread-local fast path.
 * 
 *       - If they differ, a foreign thread has touched the storage, and it must
 *         be promoted to the shared state.
 * 
 *   This promotion is executed at a safepoint boundary managed by the STW
 *   executor, so all threads observe the transition — and the newly set `shared`
 *   flag — uniformly. After promotion, the flag alone routes every access to the
 *   shared protocol, and the per-access creator comparison is no longer needed.
 * 
 *       thread-local storage
 *           --> safepoint
 *           --> shared promotion
 *           --> shared storage
 * 
 *   After promotion, all threads observe the array as shared.
 * 
 *  ----------------------------------------------------------------------------
 *   Thread-Local Expansion
 *  ----------------------------------------------------------------------------
 * 
 *   If the creator thread expands a thread-local array or dictionary, the old
 *   storage is not destructively resized. Instead, the creator thread allocates
 *   a fresh generation, copies the elements, and links it via newer forwarding.
 * 
 *       Thread-local storage
 *           -> [Expand Triggered]
 * 	  -> Thread-Local Newer Allocated
 *           -> Old Generation Remains Readable
 *           -> Safepoint Boundary Crossed
 *           -> GC collects old storage
 * 
 *   By enforcing the exact same copy-publish lifecycle for both thread-local and
 *   shared expansions, the runtime preserves a single, unified structural
 *   invariant.
 * 
 *   No reader holds the old storage across the next safepoint. This keeps the
 *   rule identical to shared expansion and avoids a separate reclamation
 *   protocol.
 * 
 *  ----------------------------------------------------------------------------
 *   Shared Storage
 *  ----------------------------------------------------------------------------
 * 
 *   Once promoted to shared status, the storage shifts to a read-optimized
 *   concurrent protocol.
 * 
 *     Shared reads:
 * 
 *       - do not acquire the write lock
 *       - do not perform reader-side RMW operations
 *       - follow newer forwarding before the read begins
 * 
 *   Shared writers serialize by acquiring the object-local lock, performing
 *   the in-place value write.
 * 
 *     Shared writes:
 * 
 *       - acquire the object-local write lock
 *       - update the sequence counter to mark the value unstable
 *       - perform the in-place value write
 *       - update the sequence counter again to mark the value stable
 * 
 *   Therefore, normal shared writes mutate values in place but do not mutate the
 *   storage topology.
 * 
 *  ----------------------------------------------------------------------------
 *   Shared Expansion
 *  ----------------------------------------------------------------------------
 * 
 *   When a shared array or dictionary requires expansion or rehashing, it performs
 *   a non-destructive structural mutation using our copy-publish pipeline:
 * 
 *       Shared Current -> [Acquire Write Lock]
 *                      -> [Allocate Newer Storage]
 *                      -> [Copy & Rehash]
 *                      -> [Publish Newer via Release Store]
 *                      -> [Release Write Lock]
 *                      -> [Old Storage Remains Safely Readable by Pre-Boundary Readers]
 *                      -> [Safepoint Boundary Reached]
 *                      -> [Stale Storage Naturally Reclaimed by GC]
 * 
 *   Readers that already started before publication may continue reading the old
 *   storage until their next safepoint.
 * 
 *   Readers that start after publication follow newer forwarding and read the
 *   newer storage.
 * 
 *   The old storage is never reclaimed immediately after publication. Its
 *   lifetime is synchronized by the VM safepoint mechanism and GC.
 * 
 *  ----------------------------------------------------------------------------
 *   GC Entry and Structural Lifetime
 *  ----------------------------------------------------------------------------
 * 
 *   Entering GC is also a safepoint synchronization boundary for the entire
 *   runtime.
 * 
 *   Before the actual GC mechanics execute, a strict synchronization handshake
 *   takes place:
 * 
 *       - the executing thread becomes non-inflight
 *       - one thread is promoted to the STW executor
 *       - all other threads must become non-inflight
 * 
 *   Once all threads are non-inflight, no thread can still be reading an old
 *   storage generation from before the safepoint.
 * 
 *   Additionally, the runtime enforces a re-acquisition invariant: a managed
 *   thread may never cache a raw storage pointer across a safepoint. After any
 *   safepoint, before touching the object again, a thread must re-load the
 *   storage pointer from the object header and re-resolve `newer`. This is an
 *   internal rule maintained entirely by the runtime; script-level code never
 *   observes or manages it, and the mutable language semantics seen by the
 *   programmer are unchanged.
 * 
 *   Consequently, it is guaranteed that no thread can still be reading or
 *   holding a pointer to an old structural generation superseded prior to the
 *   safepoint: any pointer held before the safepoint has been discarded, and
 *   any pointer acquired afterward necessarily resolves to the current
 *   generation. Storage generations superseded via `newer` before the
 *   safepoint can therefore be treated as unreachable and reclaimed by GC.
 * 
 *   In short:
 * 
 *       - newer forwarding publishes the next structural generation
 *       - safepoint ends the lifetime of pre-boundary readers
 *       - GC reclaims old structural generations
 * 
 *  ----------------------------------------------------------------------------
 *   Summary
 *  ----------------------------------------------------------------------------
 * 
 *   The complete, unified state transitions of the Noct object model can be
 *   summarized as:
 * 
 *       Thread-Local Storage
 *           -> [Safepoint Promotion]
 *           -> Shared Storage
 * 
 *       Thread-Local Storage
 *           -> [Creator Expansion]
 * 	  -> Old + Newer Storage
 * 	  -> [Safepoint]
 * 	  -> GC Collects Old
 * 
 *       Shared Storage
 *           -> [Locked Expansion]
 * 	  -> Old + Newer Storage
 * 	  -> [Safepoint]
 * 	  -> GC Collects Old
 * 
 *   The core invariants that must be preserved at all times are:
 * 
 *       - Structural mutation is copy-publish.
 * 
 *       - Value mutation is in-place.
 * 
 *       - Stale structural generations survive until the next safepoint.
 * 
 *   Synchronization responsibility table:
 * 
 *    Mechanism              Protects / guarantees
 *    --------------------------------------------------------------------------
 *    write_lock             Excludes concurrent writers.
 * 
 *    newer forwarding       Publishes a new structural generation.
 *                           Prevents destructive resize/rehash visibility.
 * 
 *    safepoint              Ends the lifetime of pre-boundary readers.
 *                           Allows GC to reclaim old structural generations.
 * 
 *    STW executor           Serializes GC, shared promotion, and structural
 *                           lifetime-boundary processing.
 * 
 *    shared flag            Selects thread-local fast path vs shared protocol.
 * 
 *    dict key.type          Publication word for dictionary entry insertion.
 *                           Readers may inspect key pointer only after seeing
 *                           key.type == STRING.
 * 
 *  ----------------------------------------------------------------------------
 *   Design Philosophy
 *  ----------------------------------------------------------------------------
 * 
 *   This object model is explicitly NOT intended to be:
 * 
 *       - universally lock-free
 *       - wait-free
 *       - maximally scalable at any complexity cost
 * 
 * 
 *   Instead, the design prioritizes:
 * 
 *       - low implementation complexity
 * 
 *       - predictable latency
 * 
 *       - low runtime footprint
 * 
 *       - portability
 * 
 *       - VM/GC integration
 * 
 *       - read-mostly performance
 * 
 *   The goal is to provide a practical synchronization model suitable for
 *   lightweight dynamic language runtimes that maximizes read performance while
 *   preserving native mutable scripting semantics.
 * 
 *  ----------------------------------------------------------------------------
 *   Evaluation (to be evaluated)
 *  ----------------------------------------------------------------------------
 * 
 *   We evaluate the performance of the proposed object model using
 *   microbenchmarks and real-world game engine workloads on modern and classic
 *   SMP architectures (Intel Lunar Lake, Apple M5, and Apple PowerPC G5)
 * 
 *   1. Read-Mostly Scalability (Microbenchmark)
 * 
 *    - Measure property lookup throughput with varying thread counts (1 to 16)
 *      under a 99% read / 1% write workload.
 * 
 *    - Expected result: Near-linear scalability due to RMW-free shared reads.
 * 
 *   2. Write Performance
 * 
 *    - Compare in-place shared writes against standard mutex-locked dict writes.
 * 
 *    - Expected result: Shared writes incur slightly higher latency due to 
 *      write lock, but prevent reader degradation.
 * 
 *   3. Structural Copy-Publish and GC Pause Times
 * 
 *    - Evaluate the impact of thread-local and shared dictionary expansion 
 *      on young copy GC pause times.
 * 
 *    - Expected result: Minimal impact on STW duration since old generation
 *      reclamation is seamlessly integrated into the scavenge phase.
 * 
 *   4. Real-World Engine Workload (Playfield Engine Benchmark)
 * 
 *    - Measure frame rate stability and script execution throughput under
 *      heavy multithreaded background resource loading.
 * 
 *    - Result: Multithreaded execution exhibits only a X% performance 
 *      degradation compared to the single-threaded baseline mode.
 * 
 *  ----------------------------------------------------------------------------
 *   Future Work
 *  ----------------------------------------------------------------------------
 * 
 *    1. Shared to Thread-Local Demotion
 *     - Objects that are initially promoted to shared state but subsequently
 *       accessed only by a single thread can be demoted back to thread-local
 *       state. This transition can be safely coordinated at a young GC safepoint
 *       boundary after a specific survival threshold.
 * 
 *    2. Dynamic Rehash Threshold Tuning
 *     - Optimize the 75% load factor threshold for dictionary expansion based on
 *       runtime hardware cache miss counters (PMC coordination).
 * 
 *    3. Architecture-Specific Atomic Optimizations
 *     - Utilize AArch64 'LDAPR' (Load-Acquire RCpc) instructions to further
 *       optimize the shared read path on weakly-ordered hardware.
 * 
 *  ----------------------------------------------------------------------------
 *   Conclusion
 *  ----------------------------------------------------------------------------
 * 
 *   In this whitepaper, we proposed a mutable object model that eliminates
 *   reader-side Read-Modify-Write (RMW) synchronization by unifying structural
 *   lifetime coordination with the existing VM safepoint and GC infrastructure.
 *   By decoupling in-place value mutation from structural copy-publish
 *   expansion, the Noct runtime achieves deterministic and highly scalable
 *   shared reads without the architectural complexity of speculative JIT
 *   invalidations or heavyweight hazard pointer tracking.
 */

#include <noct/noct.h>
#include "objectmodel.h"
#include "runtime.h"
#include "gc.h"
#include "atomic.h"

#include <stdio.h>
#include <assert.h>

/* False Assertion */
#define NO_SPACE_FOR_DICTIONARY		(0)

/*
 * ============================================================================
 *  STW Request Helpers
 * ============================================================================
 *
 *  STW request invariant:
 *
 *   - A thread raises stw_request_counter before trying to become the
 *     STW executor.
 *
 *   - Once raised, the request is not lowered merely because another
 *     thread is currently the executor.
 *
 *   - The request is lowered only by the thread itself, after it has
 *     successfully become the STW executor and completed its STW section.
 *
 *   - Therefore, stw_request_counter == 0 means that all raised STW
 *     requests have completed their executor sections.
 */

/* Raises a STW request for the current thread. */
static INLINE void
raise_stw_request(
	struct rt_env *env)
{
	assert(!env->is_stw_raised);

	/* Increments the global STW request counter and marks this thread active. */
	atomic_fetch_add_acquire_int(&env->vm->stw_request_counter, 1);
	env->is_stw_raised = true;
}

/* Lowers the STW request for the current thread. */
static INLINE void
lower_stw_request(
	struct rt_env *env)
{
	assert(env->is_stw_raised);

	/* Decrements the global STW request counter and clears the local flag. */
	atomic_fetch_sub_release_int(&env->vm->stw_request_counter, 1);
	env->is_stw_raised = false;
}

/* Checks whether any thread has a pending STW request. */
static INLINE bool
check_if_stw_requests_raised(
	struct rt_env *env)
{
	int count;

	/* Loads the active STW request count. */
	count = atomic_load_acquire_int(&env->vm->stw_request_counter);
	if (count == 0)
		return false;

	/* Succeeded: one or more STW requests are active. */
	return true;
}

/* Waits until all raised STW requests have completed. */
static INLINE void
ensure_all_stw_requests_completed(
	struct rt_env *env)
{
	uint64_t cpu_relax_base;
	bool raised;

	/*
	 * This function is called by a non-STW-executor thread that has already
	 * entered a safepoint. It waits until every raised STW request has
	 * been processed by some STW executor.
	 */
	assert(!env->is_in_flight);
	assert(!env->is_stw_executor);

	/* Spins until every raised STW request has been lowered. */
	cpu_relax_base = CPU_RELAX_BASE_INITIALIZER;
	raised = check_if_stw_requests_raised(env);
	while (raised) {
		cpu_relax(&cpu_relax_base);
		raised = check_if_stw_requests_raised(env);
	}
}

/*
 * ============================================================================
 *  Safepoint Helpers
 * ============================================================================
 *
 *  in_flight_counter invariant:
 *
 *   - in_flight_counter counts mutator threads that are outside safepoints.
 *   - enter_safepoint() decrements it exactly once.
 *   - leave_safepoint() increments it exactly once.
 *   - env->is_safepoint prevents double-enter and double-leave.
 *
 *  Therefore, when the STW-executor observes in_flight_counter == 0, all
 *  mutator threads are parked at safepoints and no pre-boundary reader is still
 *  executing.
 */

/* Marks the current thread non-inflight and enters a safepoint. */
static INLINE void
enter_safepoint(
	struct rt_env *env)
{
	assert(env->is_in_flight);

	/* Release-decrements so the STW executor observes our safepoint entry. */
	atomic_fetch_sub_release_int(&env->vm->in_flight_counter, 1);
	env->is_in_flight = false;
}

/* Marks the current thread in-flight and leaves the safepoint. */
static INLINE void
leave_safepoint(
	struct rt_env *env)
{
	assert(!env->is_in_flight);

	/* Release-increments so the STW executor observes our return to execution. */
	atomic_fetch_add_release_int(&env->vm->in_flight_counter, 1);
	env->is_in_flight = true;
}

/* Waits for all other mutator threads to reach their safepoints. */
static INLINE void
ensure_all_threads_reach_safepoints(
	struct rt_env *env)
{
	uint64_t cpu_relax_base;
	int in_flight;

	assert(!env->is_in_flight);
	assert(env->is_stw_executor);

	/* Spins until no mutator thread remains in-flight. */
	cpu_relax_base = CPU_RELAX_BASE_INITIALIZER;
	in_flight = atomic_load_acquire_int(&env->vm->in_flight_counter);
	while (in_flight > 0) {
		cpu_relax(&cpu_relax_base);
		in_flight = atomic_load_acquire_int(&env->vm->in_flight_counter);
	}
}

/* Synchronizes the current thread at a safepoint if any STW request is raised. */
static INLINE void
synchronize_safepoints(
	struct rt_env *env)
{
	bool raised;

	assert(env->is_in_flight);
	assert(!env->is_stw_executor);

retry:
	/* Fast-paths out when no STW request is pending. */
	raised = check_if_stw_requests_raised(env);
	if (!raised)
		return;

	/* Parks at a safepoint until all pending STW sections finish. */
	enter_safepoint(env);
	ensure_all_stw_requests_completed(env);
	leave_safepoint(env);

	/* Re-checks in case another STW request arrived while leaving. */
	goto retry;
}

/*
 * ============================================================================
 *  STW Executor Promotion Helpers
 * ============================================================================
 *
 *  STW-executor invariant:
 *
 *   - A thread must enter a safepoint before becoming the STW-executor.
 *   - The STW-executor itself is non-inflight while executing the STW section.
 *   - The STW-executor may execute GC, shared promotion, or structural lifetime
 *     boundary processing.
 *   - A thread must demote from the STW-executor before leaving the safepoint.
 */

/* Attempts to acquire the exclusive STW-executor role. */
static INLINE bool
try_promote_to_stw_executor(
	struct rt_env *env)
{
	int old;

	assert(!env->is_stw_executor);

	/* Claims the executor lock if no other thread currently holds it. */
	old = atomic_fetch_add_acquire_int(&env->vm->stw_executor_lock, 1);
	if (old == 0) {
		env->is_stw_executor = true;
		return true;
	}

	atomic_fetch_sub_release_int(&env->vm->stw_executor_lock, 1);

	/* Reports that another thread is already the STW executor. */
	return false;
}

/* Waits for the current STW executor to release the executor role. */
static INLINE void
wait_for_stw_executor_demotion(
	struct rt_env *env)
{
	uint64_t cpu_relax_base;
	int lock_val;

	assert(!env->is_stw_executor);

	/* Spins until the active STW executor demotes. */
	cpu_relax_base = CPU_RELAX_BASE_INITIALIZER;
	lock_val = atomic_load_acquire_int(&env->vm->stw_executor_lock);
	while (lock_val > 0) {
		cpu_relax(&cpu_relax_base);
		lock_val = atomic_load_acquire_int(&env->vm->stw_executor_lock);
	}
}

/* Promotes the current safepoint-parked thread to the STW executor. */
static INLINE void
promote_to_stw_executor(
	struct rt_env *env)
{
	bool promoted;

	assert(!env->is_in_flight);
	assert(!env->is_stw_executor);

	/* Signals all other threads to park at their next safepoint. */
	raise_stw_request(env);

retry:
	/* Attempts to become the STW executor and waits for all threads to park. */
	promoted = try_promote_to_stw_executor(env);
	if (promoted) {
		ensure_all_threads_reach_safepoints(env);
		return;
	}

	/* Waits for the current executor to finish before retrying promotion. */
	wait_for_stw_executor_demotion(env);
	goto retry;
}

/* Demotes the current thread from the STW-executor role. */
static INLINE void
demote_from_stw_executor(
	struct rt_env *env)
{
	assert(env->is_stw_executor);

	/* Releases the executor lock and lowers this thread's STW request. */
	atomic_fetch_sub_release_int(&env->vm->stw_executor_lock, 1);
	lower_stw_request(env);
	env->is_stw_executor = false;
}

/*
 * ============================================================================
 *  Write Lock Helpers
 * ============================================================================
 */

/* Attempts to acquire the object-local write lock for an array. */
static INLINE bool
add_try_array_write_lock(
	struct rt_env *env,
	struct rt_array *arr)
{
	uint64_t cpu_relax_base;
	int old;

	UNUSED_PARAMETER(env);

	/*
	 * Fails without writing while the lock is held, so that waiting
	 * threads do not keep the lock word away from zero.
	 */
	if (atomic_load_relaxed_int(&arr->write_lock) != 0) {
		cpu_relax_base = CPU_RELAX_BASE_INITIALIZER;
		cpu_relax(&cpu_relax_base);
		return false;
	}

	/* Attempts a non-blocking acquire of the array write lock. */
	old = atomic_fetch_add_acquire_int(&arr->write_lock, 1);
	if (old > 0) {
		atomic_fetch_sub_release_int(&arr->write_lock, 1);
		return false;
	}

	/* Succeeded: the caller holds the array write lock. */
	return true;
}

/* Attempts to acquire the object-local write lock for a dictionary. */
static INLINE bool
add_try_dict_write_lock(
	struct rt_env *env,
	struct rt_dict *dict)
{
	uint64_t cpu_relax_base;
	int old;

	UNUSED_PARAMETER(env);

	/*
	 * Fails without writing while the lock is held, so that waiting
	 * threads do not keep the lock word away from zero.
	 */
	if (atomic_load_relaxed_int(&dict->write_lock) != 0) {
		cpu_relax_base = CPU_RELAX_BASE_INITIALIZER;
		cpu_relax(&cpu_relax_base);
		return false;
	}

	/* Attempts a non-blocking acquire of the dictionary write lock. */
	old = atomic_fetch_add_acquire_int(&dict->write_lock, 1);
	if (old > 0) {
		atomic_fetch_sub_release_int(&dict->write_lock, 1);
		return false;
	}

	/* Succeeded: the caller holds the dictionary write lock. */
	return true;
}

/* Releases the object-local write lock for an array. */
static INLINE void
sub_array_write_unlock(
	struct rt_env *env,
	struct rt_array *arr)
{
	UNUSED_PARAMETER(env);

	atomic_fetch_sub_release_int(&arr->write_lock, 1);
}

/* Releases the object-local write lock for a dictionary. */
static INLINE void
sub_dict_write_unlock(
	struct rt_env *env,
	struct rt_dict *dict)
{
	UNUSED_PARAMETER(env);

	atomic_fetch_sub_release_int(&dict->write_lock, 1);
}

/*
 * ============================================================================
 *  SeqLock Helpers
 * ============================================================================
 *
 *  SeqLock invariant:
 *
 *   - SeqLock protects only multi-word rt_value load/store consistency.
 *   - SeqLock does not protect structural mutation.
 *   - Structural mutation is protected by copy-publish and safepoint lifetime.
 *   - Writers must hold the object write lock while updating the SeqLock.
 *   - Readers must not acquire the write lock. They only retry when the SeqLock
 *     changes or is odd.
 */

/* Advances an array's SeqLock counter to mark a write boundary. */
static INLINE void
increment_array_seqlock(
	struct rt_env *env,
	struct rt_array *arr)
{
	UNUSED_PARAMETER(env);

	atomic_fetch_add_release_int(&arr->seqlock, 1);
}

/* Advances a dictionary's SeqLock counter to mark a write boundary. */
static INLINE void
increment_dict_seqlock(
	struct rt_env *env,
	struct rt_dict *dict)
{
	UNUSED_PARAMETER(env);

	atomic_fetch_add_release_int(&dict->seqlock, 1);
}

/* Loads an array's current SeqLock counter with acquire ordering. */
static INLINE int
get_array_seqlock(
	struct rt_env *env,
	struct rt_array *arr)
{
	int seq;

	UNUSED_PARAMETER(env);

	seq = atomic_load_acquire_int(&arr->seqlock);

	/* Succeeded: returns the sampled sequence number. */
	return seq;
}

/* Loads a dictionary's current SeqLock counter with acquire ordering. */
static INLINE int
get_dict_seqlock(
	struct rt_env *env,
	struct rt_dict *dict)
{
	int seq;

	UNUSED_PARAMETER(env);

	seq = atomic_load_acquire_int(&dict->seqlock);

	/* Succeeded: returns the sampled sequence number. */
	return seq;
}

/*
 * ============================================================================
 *  GC In-Progress Count Helpers
 * ============================================================================
 */

/* Increments the nested GC depth counter. */
static INLINE void
increment_gc_in_progress_count(
	struct rt_env *env)
{
	UNUSED_PARAMETER(env);

	atomic_fetch_add_release_int(&env->vm->gc_in_progress_counter, 1);
}

/* Decrements the nested GC depth counter. */
static INLINE void
decrement_gc_in_progress_count(
	struct rt_env *env)
{
	UNUSED_PARAMETER(env);

	atomic_fetch_sub_release_int(&env->vm->gc_in_progress_counter, 1);
}

/* Checks whether a garbage collection is already active on this VM. */
static INLINE bool
check_if_nested_gc(
	struct rt_env *env)
{
	int count;

	/* Loads the active GC nesting count. */
	count = atomic_load_acquire_int(&env->vm->gc_in_progress_counter);
	if (count > 0)
		return true;

	/* Reports that no outer GC is active. */
	return false;
}

/*
 * ============================================================================
 *  Object Pointer Acquisition Helpers
 * ============================================================================
 *
 *  Object pointer acquisition invariant:
 *
 *   - A normal mutator may follow object pointers only while it is in-flight
 *     (in-flight = not in a safepoint).
 *   - A thread in a safepoint may follow object pointers only if it is the
 *     STW-executor.
 *
 *   This is required because a non-executor safepoint thread is logically
 *   parked. It must not observe or retain object pointers while GC or
 *   structural boundary processing may be in progress.
 *
 *  Newer forwarding invariant:
 *
 *   - A mutator writes newer exactly once, from null to the successor.
 *   - The GC may rewrite newer to a later generation while all threads are
 *     stopped.
 *   - newer is published with release ordering after the new storage has been
 *     fully initialized.
 *   - Readers follow newer with acquire ordering before starting a read.
 *   - Old storage remains valid until a safepoint boundary.
 *   - GC may reclaim old storage only after no pre-boundary reader can still
 *     hold it. Old storage in the tenure region stays until the old GC.
 */

/* Resolves the latest structural generation of an array. */
static INLINE struct rt_array *
follow_array_pointer(
	struct rt_env *env,
	struct rt_value *arr_val)
{
	struct rt_array *arr;
	struct rt_array *next;

	assert(env != NULL);
	assert(arr_val != NULL);
	assert(arr_val->type == NOCT_VALUE_ARRAY);
	assert(env->is_in_flight || (!env->is_in_flight && env->is_stw_executor));

	/* Acquire-loads the root pointer in case a prior GC moved the object. */
	arr = atomic_load_acquire_ptr((void **)&arr_val->val.arr);

	/* Follows the newer forwarding chain to the newest generation. */
	next = atomic_load_acquire_ptr((void **)&arr->newer);
	while (next != NULL) {
		arr = next;
		next = atomic_load_acquire_ptr((void **)&arr->newer);
	}

	/* Succeeded: returns the current array storage generation. */
	return arr;
}

/* Resolves the latest structural generation of a dictionary. */
static INLINE struct rt_dict *
follow_dict_pointer(
	struct rt_env *env,
	struct rt_value *dict_val)
{
	struct rt_dict *dict;
	struct rt_dict *next;

	assert(env != NULL);
	assert(dict_val != NULL);
	assert(dict_val->type == NOCT_VALUE_DICT);

	/* Acquire-loads the root pointer in case a prior GC moved the object. */
	dict = atomic_load_acquire_ptr((void **)&dict_val->val.dict);

	/* Follows the newer forwarding chain to the newest generation. */
	next = atomic_load_acquire_ptr((void **)&dict->newer);
	while (next != NULL) {
		dict = next;
		next = atomic_load_acquire_ptr((void **)&dict->newer);
	}

	/* Succeeded: returns the current dictionary storage generation. */
	return dict;
}

/*
 * ============================================================================
 *  Shared Flag and Promotion Helpers
 * ============================================================================
 *
 *  Shared promotion invariant:
 *
 *   - Promotion changes only the ownership state, not the structural generation.
 *   - Promotion must happen at a safepoint boundary by the STW-executor.
 *   - After the shared flag is published, no thread may use the thread-local
 *     fast path for that storage. This is ensured by safepoint synchronization.
 */

/* Marks an array as shared under STW synchronization. */
static INLINE void
publish_array_shared(
	struct rt_env *env,
	struct rt_array *arr)
{
	assert(env->is_stw_executor);
	assert(!arr->shared);

	/* Publishes the shared flag with release ordering. */
	atomic_store_release_int(&arr->shared, 1);
}

/* Marks a dictionary as shared under STW synchronization. */
static INLINE void
publish_dict_shared(
	struct rt_env *env,
	struct rt_dict *dict)
{
	assert(env->is_stw_executor);
	assert(!dict->shared);

	/* Publishes the shared flag with release ordering. */
	atomic_store_release_int(&dict->shared, 1);
}

/* Promotes a thread-local array to shared state at a safepoint boundary. */
static INLINE void
promote_array_to_shared(
	struct rt_env *env,
	struct rt_value *arr_val)
{
	struct rt_array *arr;
	int shared;

	/* Acquires the STW executor role to synchronize all threads. */
	enter_safepoint(env);
	promote_to_stw_executor(env);

	/*
	 * Another thread may have promoted this array while we waited for STW.
	 * Recheck the newest storage under STW before calling publish_array_shared().
	 */
	arr = follow_array_pointer(env, arr_val);
	shared = atomic_load_acquire_int(&arr->shared);
	if (!shared)
		publish_array_shared(env, arr);

	/* Ensures all threads observe the transition before leaving STW. */
	ensure_all_threads_reach_safepoints(env);
	demote_from_stw_executor(env);
	leave_safepoint(env);
}

/* Promotes a thread-local dictionary to shared state at a safepoint boundary. */
static INLINE void
promote_dict_to_shared(
	struct rt_env *env,
	struct rt_value *dict_val)
{
	struct rt_dict *dict;
	int shared;

	/* Acquires the STW executor role to synchronize all threads. */
	enter_safepoint(env);
	promote_to_stw_executor(env);

	/*
	 * Another thread may have promoted this dictionary while we waited for STW.
	 * Recheck the newest storage under STW before calling publish_dict_shared().
	 */
	dict = follow_dict_pointer(env, dict_val);
	shared = atomic_load_acquire_int(&dict->shared);
	if (!shared)
		publish_dict_shared(env, dict);

	/* Ensures all threads observe the transition before leaving STW. */
	ensure_all_threads_reach_safepoints(env);
	demote_from_stw_executor(env);
	leave_safepoint(env);
}

/*
 * ============================================================================
 *  Read Access Guarantee Helpers
 * ============================================================================
 */

/* Synchronizes safepoints and returns a readable array generation. */
static INLINE struct rt_array *
start_array_read(
	struct rt_env *env,
	struct rt_value *arr_val)
{
	struct rt_array *arr;

retry:
	/* Synchronizes at any pending safepoint and resolves the newest storage. */
	synchronize_safepoints(env);
	arr = follow_array_pointer(env, arr_val);

	/* Promotes foreign thread-local arrays to shared before reading. */
	if (!arr->shared && env != arr->creator) {
		promote_array_to_shared(env, arr_val);
		goto retry;
	}

	/* Succeeded: arr remains valid until this thread hits a safepoint. */
	return arr;
}

/* Synchronizes safepoints and returns a readable dictionary generation. */
static INLINE struct rt_dict *
start_dict_read(
	struct rt_env *env,
	struct rt_value *dict_val)
{
	struct rt_dict *dict;

retry:
	/* Synchronizes at any pending safepoint and resolves the newest storage. */
	synchronize_safepoints(env);
	dict = follow_dict_pointer(env, dict_val);

	/* Promotes foreign thread-local dictionaries to shared before reading. */
	if (!dict->shared && env != dict->creator) {
		promote_dict_to_shared(env, dict_val);
		goto retry;
	}

	/* Succeeded: dict remains valid until this thread hits a safepoint. */
	return dict;
}

/* Synchronizes safepoints and returns two readable dictionary generations. */
static INLINE void
start_dict_read2(
	struct rt_env *env,
	struct rt_value *dict1_val,
	struct rt_value *dict2_val,
	struct rt_dict **dict1,
	struct rt_dict **dict2)
{
	struct rt_dict *d1;
	struct rt_dict *d2;

retry:
	/* Synchronizes at any pending safepoint before acquiring pointers. */
	synchronize_safepoints(env);

	/* Resolves the first dictionary and promotes it if foreign. */
	d1 = follow_dict_pointer(env, dict1_val);
	if (!d1->shared && env != d1->creator) {
		promote_dict_to_shared(env, dict1_val);
		goto retry;
	}

	/* Resolves the second dictionary and promotes it if foreign. */
	d2 = follow_dict_pointer(env, dict2_val);
	if (!d2->shared && env != d2->creator) {
		promote_dict_to_shared(env, dict2_val);
		goto retry;
	}

	*dict1 = d1;
	*dict2 = d2;
}

/*
 * ============================================================================
 *  Expand Helpers
 * ============================================================================
 *
 *  Expand allocation invariant:
 *
 *   - If allocation may trigger GC or safepoint synchronization, the storage
 *     pointer obtained before allocation must not be trusted after allocation.
 *   - After allocation, the current storage must be followed again.
 *   - If the operation requires a write lock, the lock must protect the same
 *     current storage that receives the newer publication.
 */

/*
 * Expands an array by copy-publishing a new structural generation.
 *
 * It does not wait for another thread.  When one is in the way, it succeeds
 * with is_expanded set to false, and the caller starts over.  A resize also
 * stores the new capacity as the size.
 */
static INLINE bool
expand_array(
	struct rt_env *env,
	struct rt_value *arr_val,
	struct rt_array *arr,
	size_t size,
	bool is_resize,
	bool *is_expanded)
{
	struct rt_array *new_arr;
	struct rt_array *newer;
	size_t old_size;
	size_t i;
	bool locked;

	locked = false;
	*is_expanded = false;

	/* Promotes foreign thread-local arrays before attempting expansion. */
	if (!arr->shared && env != arr->creator) {
		promote_array_to_shared(env, arr_val);
		return true;
	}

	/*
	 * Takes the array write lock even when thread-local because
	 * rt_gc_alloc_array() may hit a safepoint where another thread
	 * promotes and writes to this array.
	 */
	locked = add_try_array_write_lock(env, arr);
	if (!locked)
		return true;

	/* Restarts if another thread already superseded this generation. */
	newer = atomic_load_acquire_ptr((void **)&arr->newer);
	if (newer != NULL) {
		sub_array_write_unlock(env, arr);
		return true;
	}

	/* Allocates the new array storage generation. */
	new_arr = rt_gc_alloc_array(env, size);
	if (new_arr == NULL) {
		if (locked) {
			arr = follow_array_pointer(env, arr_val);
			sub_array_write_unlock(env, arr);
		}

		return false;
	}

	/* Re-follows the array pointer because allocation may have run GC. */
	arr = follow_array_pointer(env, arr_val);

	/* Copies elements into the new generation with write barriers. */
	old_size = arr->size;
	if (old_size >= size)
		old_size = size;

	new_arr->size = old_size;
	for (i = 0; i < old_size; i++) {
		new_arr->table[i] = arr->table[i];
		rt_gc_array_write_barrier(env, new_arr, i, &new_arr->table[i]);
	}

	/* Counts the empty elements, too, before others see the array. */
	if (is_resize)
		new_arr->size = size;

	/* Preserves ownership state on the successor generation. */
	new_arr->shared = arr->shared;
	new_arr->creator = arr->creator;

	/* Pre-locks the new generation so writers wait until old is unlocked. */
	if (locked)
		add_try_array_write_lock(env, new_arr);

	/* Publishes the new generation via release store on newer. */
	atomic_store_release_ptr((void **)&arr->newer, new_arr);

	/*
	 * Records an old generation in tenure, whose link the GC updates.
	 * There must be no safepoint between the publication and this call,
	 * or a young collection misses the new generation.
	 */
	rt_gc_newer_write_barrier(env, &arr->head);

	/* Releases the old generation lock before the new generation lock. */
	if (locked) {
		sub_array_write_unlock(env, arr);
		sub_array_write_unlock(env, new_arr);
	}

	/* Succeeded: caller must restart from the newest generation. */
	*is_expanded = true;
	return true;
}

/* Expands a dictionary by copy-publishing a new structural generation. */
static INLINE bool
expand_dict(
	struct rt_env *env,
	struct rt_value *dict_val,
	struct rt_dict *dict,
	size_t size)
{
	struct rt_dict *new_dict;
	struct rt_dict *newer;
	size_t old_alloc_size;
	size_t i;
	size_t j;
	size_t index;
	bool locked;

	locked = false;

	/* Promotes foreign thread-local dictionaries before attempting expansion. */
	if (!dict->shared && env != dict->creator) {
		promote_dict_to_shared(env, dict_val);
		return true;
	}

	/*
	 * Takes the dictionary write lock even when thread-local because
	 * rt_gc_alloc_dict() may hit a safepoint where another thread
	 * promotes and writes to this dictionary.
	 */
	locked = add_try_dict_write_lock(env, dict);
	if (!locked)
		return true;

	/* Restarts if another thread already superseded this generation. */
	newer = atomic_load_acquire_ptr((void **)&dict->newer);
	if (newer != NULL) {
		sub_dict_write_unlock(env, dict);
		return true;
	}

	/* Allocates the new dictionary storage generation. */
	new_dict = rt_gc_alloc_dict(env, size);
	if (new_dict == NULL) {
		if (locked) {
			dict = follow_dict_pointer(env, dict_val);
			sub_dict_write_unlock(env, dict);
		}

		return false;
	}

	/* Re-follows the dictionary pointer because allocation may have run GC. */
	dict = follow_dict_pointer(env, dict_val);

	/* Rehashes active entries into the new generation with write barriers. */
	old_alloc_size = dict->alloc_size;
	for (i = 0; i < old_alloc_size; i++) {
		if (dict->key[i].type == NOCT_VALUE_INT)
			continue;

		if (dict->key[i].type == NOCT_VALUE_FLOAT)
			continue;

		index = rt_string_hash(dict->key[i].val.str->data) & ((uint32_t)new_dict->alloc_size - 1);
		for (j = index;
		     j != ((index - 1 + new_dict->alloc_size) & (new_dict->alloc_size - 1));
		     j = (j + 1) & ((uint32_t)new_dict->alloc_size - 1)) {
			if (new_dict->key[j].type == NOCT_VALUE_INT) {
				new_dict->key[j] = dict->key[i];
				new_dict->value[j] = dict->value[i];
				rt_gc_dict_write_barrier(env, new_dict, &new_dict->key[j]);
				rt_gc_dict_write_barrier(env, new_dict, &new_dict->value[j]);
				break;
			}
		}
	}

	new_dict->size = dict->size;

	/* Transfers native handle ownership and frozen state to the successor. */
	new_dict->native_pointer = dict->native_pointer;
	new_dict->native_finalizer = dict->native_finalizer;
	new_dict->is_frozen = dict->is_frozen;

	/* Preserves ownership state on the successor generation. */
	new_dict->shared = dict->shared;
	new_dict->creator = dict->creator;

	/* Pre-locks the new generation so writers wait until old is unlocked. */
	if (locked)
		add_try_dict_write_lock(env, new_dict);

	/* Publishes the new generation via release store on newer. */
	atomic_store_release_ptr((void **)&dict->newer, new_dict);
	dict->native_pointer = NULL;
	dict->native_finalizer = NULL;

	/*
	 * Records an old generation in tenure, whose link the GC updates.
	 * There must be no safepoint between the publication and this call,
	 * or a young collection misses the new generation.
	 */
	rt_gc_newer_write_barrier(env, &dict->head);

	/* Releases the old generation lock before the new generation lock. */
	if (locked) {
		sub_dict_write_unlock(env, dict);
		sub_dict_write_unlock(env, new_dict);
	}

	/* Succeeded: caller must restart from the newest generation. */
	return true;
}

/*
 * ===========================================================================
 *  Array
 * ===========================================================================
 */

/*
 * Creates an empty array value with default initial capacity.
 */
bool
om_make_array(
	struct rt_env *env,
	struct rt_value *val)
{
	struct rt_array *arr;
	uint32_t start_size;

	start_size = 16;

	/* Allocates the backing array object in the GC heap. */
	arr = rt_gc_alloc_array(env, start_size);
	if (arr == NULL) {
		rt_out_of_memory(env);
		return false;
	}

	/* Publishes the allocated array into the caller's value slot. */
	val->type = NOCT_VALUE_ARRAY;
	val->val.arr = arr;

	/* Succeeded: the empty array is stored in val. */
	return true;
}

/*
 * Gets the current element count of an array.
 */
bool
om_get_array_size(
	struct rt_env *env,
	struct rt_value *arr_val,
	size_t *size)
{
	struct rt_array *arr;

	/* Resolves the current array generation and reads its size. */
	arr = start_array_read(env, arr_val);
	*size = arr->size;

	/* Succeeded: the array element count is stored in *size. */
	return true;
}

/*
 * Reads an element from an array at the given index.
 */
bool
om_read_array(
	struct rt_env *env,
	struct rt_value *arr_val,
	size_t index,
	struct rt_value *val)
{
	struct rt_array *arr;
	int seq1;
	int seq2;

	/* Resolves the current array generation for reading. */
	arr = start_array_read(env, arr_val);

	/* Rejects an out-of-range array index. */
	if (index >= arr->alloc_size)
		return false;

	/* Reads directly when thread-local, or under SeqLock when shared. */
	if (!arr->shared) {
		*val = arr->table[index];
	} else {
		do {
			seq1 = get_array_seqlock(env, arr);
			if (seq1 & 1) {
				seq2 = seq1;
				continue;
			}

			*val = arr->table[index];
			seq2 = get_array_seqlock(env, arr);
		} while ((seq1 != seq2) || (seq2 & 1) != 0);
	}

	/* Succeeded: the element is stored in val. */
	return true;
}

/*
 * Writes an element into an array at the given index, expanding if needed.
 */
bool
om_write_array(
	struct rt_env *env,
	struct rt_value *arr_val,
	size_t index,
	struct rt_value *val)
{
	struct rt_array *arr;
	struct rt_array *newer;
	size_t new_size;
	bool is_expanded;
	bool ok;

retry:
	/* Resolves the current array generation. */
	arr = start_array_read(env, arr_val);

	/* Expands the array via copy-publish if index exceeds capacity. */
	if (index >= arr->alloc_size) {
		new_size = arr->alloc_size * 2;
		while (index > new_size * 2)
			new_size *= 2;

		ok = expand_array(env, arr_val, arr, new_size, false, &is_expanded);
		if (!ok)
			return false;

		goto retry;
	}

	/* Writes directly on the thread-local fast path when owned by this thread. */
	if (!arr->shared) {
		if (env != arr->creator) {
			promote_array_to_shared(env, arr_val);
			goto retry;
		}

		arr->table[index] = *val;
		if (index >= arr->size)
			arr->size = index + 1;

		rt_gc_array_write_barrier(env, arr, index, val);

		/* Succeeded: the thread-local element was updated. */
		return true;
	}

	/* Acquires the shared array write lock, retrying on contention. */
	ok = add_try_array_write_lock(env, arr);
	if (!ok)
		goto retry;

	/* Restarts if a concurrent expander superseded this generation. */
	newer = atomic_load_acquire_ptr((void **)&arr->newer);
	if (newer != NULL) {
		sub_array_write_unlock(env, arr);
		goto retry;
	}

	/* Updates the slot under SeqLock so concurrent readers never observe tears. */
	assert(arr->seqlock % 2 == 0);
	increment_array_seqlock(env, arr);
	arr->table[index] = *val;
	increment_array_seqlock(env, arr);

	if (index >= arr->size)
		arr->size = index + 1;

	/* Records cross-generation references before releasing the write lock. */
	rt_gc_array_write_barrier(env, arr, index, val);
	sub_array_write_unlock(env, arr);

	/* Succeeded: the shared array element was updated. */
	return true;
}

/*
 * Resizes an array to the requested element count.
 */
bool
om_resize_array(
	struct rt_env *env,
	struct rt_value *arr_val,
	size_t req_size)
{
	struct rt_array *arr;
	bool is_expanded;
	bool ok;

	/*
	 * Copy-publishes a generation of the new size.  Starts over when
	 * another thread got in the way, because the size of a generation
	 * must not exceed its capacity.
	 */
	do {
		arr = start_array_read(env, arr_val);
		ok = expand_array(env, arr_val, arr, req_size, true, &is_expanded);
		if (!ok)
			return false;
	} while (!is_expanded);

	/* Succeeded: the array was resized. */
	return true;
}

/*
 * Makes a shallow copy of an array.
 */
bool
om_copy_array(
	struct rt_env *env,
	struct rt_value *dst,
	struct rt_value *src)
{
	struct rt_array *d;
	struct rt_array *s;
	size_t size;
	size_t copy_size;
	size_t i;

	/* Samples the source capacity. */
	s = start_array_read(env, src);

retry:
	/* Allocates the destination array with the sampled capacity. */
	size = s->alloc_size;
	d = rt_gc_alloc_array(env, size);
	if (d == NULL)
		return false;

	/*
	 * Roots the destination before re-reading src because allocation
	 * may have moved s during a GC cycle.
	 */
	dst->type = NOCT_VALUE_ARRAY;
	dst->val.arr = d;

	/*
	 * Re-resolves the source array. This may park at a safepoint where
	 * another thread runs a GC that moves the destination, so the
	 * destination is re-loaded from its root as well.
	 */
	s = start_array_read(env, src);
	d = follow_array_pointer(env, dst);

	/* Starts over if another thread resized the source meanwhile. */
	if (s->alloc_size != size)
		goto retry;

	/*
	 * Copies the elements in use.  The size is read once, because another
	 * thread may append to a shared source meanwhile.  It is also limited
	 * to the capacity of the copy, so that no size can overrun it.
	 */
	copy_size = s->size;
	if (copy_size > size)
		copy_size = size;

	for (i = 0; i < copy_size; i++) {
		d->table[i] = s->table[i];
		d->size++;
		rt_gc_array_write_barrier(env, d, i, &d->table[i]);
	}

	/* Succeeded: the copied array is stored in dst. */
	return true;
}

/*
 * ===========================================================================
 *  Dictionary
 * ===========================================================================
 */

/*
 * Creates an empty dictionary value with default initial capacity.
 */
bool
om_make_dict(
	struct rt_env *env,
	struct rt_value *val)
{
	struct rt_dict *dict;
	uint32_t start_size;

	start_size = 16;

	/* Allocates the backing dictionary object in the GC heap. */
	dict = rt_gc_alloc_dict(env, start_size);
	if (dict == NULL) {
		rt_out_of_memory(env);
		return false;
	}

	/* Publishes the allocated dictionary into the caller's value slot. */
	val->type = NOCT_VALUE_DICT;
	val->val.dict = dict;

	/* Succeeded: the empty dictionary is stored in val. */
	return true;
}

/*
 * Gets the backing slot capacity of a dictionary.
 */
bool
om_get_dict_alloc_size(
	struct rt_env *env,
	struct rt_value *val,
	size_t *size)
{
	struct rt_dict *dict;

	/* Resolves the current dictionary generation and reads its capacity. */
	dict = start_dict_read(env, val);
	*size = dict->alloc_size;

	/* Succeeded: the backing capacity is stored in *size. */
	return true;
}

/*
 * Gets the number of active entries in a dictionary.
 */
bool
om_get_dict_size(
	struct rt_env *env,
	struct rt_value *val,
	size_t *size)
{
	struct rt_dict *dict;

	/* Resolves the current dictionary generation and reads its entry count. */
	dict = start_dict_read(env, val);
	*size = dict->size;

	/* Succeeded: the active entry count is stored in *size. */
	return true;
}

/*
 * Checks whether a key exists in a dictionary.
 */
bool
om_check_dict_key(
	struct rt_env *env,
	struct rt_value *dict_val,
	struct rt_value *key,
	bool *ret)
{
	struct rt_dict *dict;
	struct rt_string *rts;
	size_t size;
	size_t index;
	size_t i;
	size_t n;
	int type;

	/* Ensures the key has a cached hash before probing. */
	rt_cache_string_hash(key->val.str);

	/* Resolves the current dictionary generation for reading. */
	dict = start_dict_read(env, dict_val);
	size = dict->alloc_size;

	/* Probes open-addressed slots starting from the key's hash index. */
	index = key->val.str->hash & (uint32_t)(size - 1);
	*ret = false;
	i = index;
	for (n = 0;
	     n < size;
	     n++, i = (i + 1) & ((uint32_t)size - 1)) {
		if (!dict->shared) {
			type = dict->key[i].type;
		} else {
			type = atomic_load_acquire_int(&dict->key[i].type);
		}

		/* Skips tombstones and stops at the first empty slot. */
		if (type == NOCT_VALUE_FLOAT)
			continue;

		if (type == NOCT_VALUE_INT)
			break;

		/* Reads the key pointer after observing type == NOCT_VALUE_STRING. */
		if (!dict->shared) {
			rts = dict->key[i].val.str;
		} else {
			rts = atomic_load_acquire_ptr((void **)&dict->key[i].val.str);
		}

		if (rts->len == key->val.str->len &&
		    rts->hash == key->val.str->hash &&
		    strcmp(rts->data, key->val.str->data) == 0) {
			*ret = true;
			break;
		}
	}

	/* Succeeded: the membership result is stored in *ret. */
	return true;
}

static bool
read_dict_impl(
	struct rt_env *env,
	struct rt_value *dict_val,
	struct rt_value *key_val,
	const char *key,
	size_t key_len,
	uint32_t key_hash,
	struct rt_value *val);

/*
 * Reads the value associated with a string key in a dictionary.
 */
bool
om_read_dict(
	struct rt_env *env,
	struct rt_value *dict_val,
	struct rt_value *key,
	struct rt_value *val)
{
	bool ok;

	/* Ensures the key has a cached hash before delegating. */
	rt_cache_string_hash(key->val.str);

	/*
	 * Passes the key value rather than its character data: the lookup
	 * may park at a safepoint where a young collection moves the key
	 * string and clears the nursery, so the data pointer is taken only
	 * after the dictionary generation is resolved.
	 */
	ok = read_dict_impl(env,
			    dict_val,
			    key,
			    NULL,
			    key->val.str->len,
			    key->val.str->hash,
			    val);
	if (!ok)
		return false;

	/* Succeeded: the value is stored in val. */
	return true;
}

/*
 * Reads the value associated with a pre-hashed key in a dictionary.
 */
bool
om_read_dict_with_hash(
	struct rt_env *env,
	struct rt_value *dict_val,
	const char *key,
	size_t key_len,
	uint32_t key_hash,
	struct rt_value *val)
{
	/* The C string key is not managed by the GC and stays valid. */
	return read_dict_impl(env, dict_val, NULL, key, key_len, key_hash, val);
}

/*
 * Looks up a pre-hashed key.  The key is either a runtime string value
 * (key_val) or a C string (key) that the GC does not move.
 */
static bool
read_dict_impl(
	struct rt_env *env,
	struct rt_value *dict_val,
	struct rt_value *key_val,
	const char *key,
	size_t key_len,
	uint32_t key_hash,
	struct rt_value *val)
{
	struct rt_dict *dict;
	struct rt_string *rts;
	size_t index;
	size_t i;
	size_t n;
	int seq1;
	int seq2;
	int type;
	bool found;

	/* Resolves the current dictionary generation for reading. */
	dict = start_dict_read(env, dict_val);

	/* Takes the key data only now that no safepoint lies ahead. */
	if (key_val != NULL)
		key = key_val->val.str->data;

	/* Probes open-addressed slots starting from the key's hash index. */
	index = key_hash & (uint32_t)(dict->alloc_size - 1);
	found = false;
	i = index;
	for (n = 0;
	     n < dict->alloc_size;
	     n++, i = (i + 1) & ((uint32_t)dict->alloc_size - 1)) {
		if (!dict->shared) {
			type = dict->key[i].type;
		} else {
			type = atomic_load_acquire_int(&dict->key[i].type);
		}

		/* Skips tombstones and stops at the first empty slot. */
		if (type == NOCT_VALUE_FLOAT)
			continue;

		if (type == NOCT_VALUE_INT)
			break;

		/* Reads the key pointer after observing type == NOCT_VALUE_STRING. */
		if (!dict->shared) {
			rts = dict->key[i].val.str;
		} else {
			rts = atomic_load_acquire_ptr((void **)&dict->key[i].val.str);
		}

		if (rts->len == key_len &&
		    rts->hash == key_hash &&
		    strcmp(rts->data, key) == 0) {
			found = true;

			/* Reads directly when thread-local, or under SeqLock when shared. */
			if (!dict->shared) {
				*val = dict->value[i];
			} else {
				do {
					seq1 = get_dict_seqlock(env, dict);
					if (seq1 & 1) {
						seq2 = seq1;
						continue;
					}

					*val = dict->value[i];
					seq2 = get_dict_seqlock(env, dict);
				} while ((seq1 != seq2) || (seq2 & 1) != 0);
			}

			break;
		}
	}

	/* Reports an error when the requested key is absent. */
	if (!found) {
		rt_error(env, N_TR("Dictionary key \"%s\" not found."), key);
		return false;
	}

	/* Succeeded: the value is stored in val. */
	return true;
}

/*
 * Reads the key and value at the given logical entry index in a dictionary.
 */
bool
om_read_dict_index(
	struct rt_env *env,
	struct rt_value *dict_val,
	size_t index,
	struct rt_value *key,
	struct rt_value *val)
{
	struct rt_dict *dict;
	int seq1;
	int seq2;
	int type;
	size_t count;
	size_t i;

	/* Resolves the current dictionary generation and validates the index. */
	dict = start_dict_read(env, dict_val);
	if (index >= dict->size) {
		rt_error(env, N_TR("Dictionary index %ld is out-of-range."), index);
		return false;
	}

	/* Walks occupied slots until the requested logical entry is reached. */
	if (!dict->shared) {
		count = 0;
		for (i = 0; i < dict->alloc_size; i++) {
			if (dict->key[i].type != NOCT_VALUE_STRING)
				continue;

			if (count++ == index) {
				*val = dict->value[i];
				*key = dict->key[i];
				break;
			}
		}

		if (i == dict->alloc_size)
			return false;
	} else {
		count = 0;
		for (i = 0; i < dict->alloc_size; i++) {
			type = atomic_load_acquire_int(&dict->key[i].type);
			if (type != NOCT_VALUE_STRING)
				continue;

			if (count++ == index) {
				key->type = NOCT_VALUE_STRING;
				key->val.str = atomic_load_acquire_ptr((void **)&dict->key[i].val.str);

				do {
					seq1 = get_dict_seqlock(env, dict);
					if (seq1 & 1) {
						seq2 = seq1;
						continue;
					}

					*val = dict->value[i];
					seq2 = get_dict_seqlock(env, dict);
				} while ((seq1 != seq2) || (seq2 & 1) != 0);

				break;
			}
		}

		if (i == dict->alloc_size)
			return false;
	}

	/* Succeeded: the key and value are stored in *key and *val. */
	return true;
}

/*
 * Writes or inserts a key-value pair into a dictionary.
 */
bool
om_write_dict(
	struct rt_env *env,
	struct rt_value *dict_val,
	struct rt_value *key,
	struct rt_value *val)
{
	struct rt_dict *dict;
	struct rt_dict *newer;
	size_t new_size;
	size_t index;
	size_t i;
	size_t n;
	size_t first_tombstone_index;
	bool is_insertion;
	bool found_tombstone;
	bool found_slot;
	bool locked;
	bool ok;

	/* Ensures the key has a cached hash before probing. */
	rt_cache_string_hash(key->val.str);

retry:
	/* Resolves the current dictionary generation. */
	dict = start_dict_read(env, dict_val);

	/* Selects the thread-local fast path or acquires the shared write lock. */
	if (!dict->shared) {
		if (env != dict->creator) {
			promote_dict_to_shared(env, dict_val);
			goto retry;
		}

		locked = false;
		goto in_place_write_phase;
	}

	ok = add_try_dict_write_lock(env, dict);
	if (!ok)
		goto retry;

	locked = true;

	/* Restarts if a concurrent expander superseded this generation. */
	newer = atomic_load_acquire_ptr((void **)&dict->newer);
	if (newer != NULL) {
		sub_dict_write_unlock(env, dict);
		goto retry;
	}

in_place_write_phase:
	/*
	 * Rejects writes to a frozen dictionary.  The flag is read here, under
	 * the write lock when shared, because Dict.freeze() sets it under the
	 * same lock: a check made before the lock could pass and then let the
	 * write land after the freeze returned.
	 */
	if (dict->is_frozen) {
		if (locked)
			sub_dict_write_unlock(env, dict);

		rt_error(env, N_TR("Dictionary is frozen."));
		return false;
	}

	/* Expands the dictionary when occupancy reaches 75 percent. */
	if (dict->size >= dict->alloc_size / 4 * 3)
		goto expand_phase;

	if (dict->size == dict->alloc_size) {
		assert(NO_SPACE_FOR_DICTIONARY);
		goto expand_phase;
	}

	/* Probes open-addressed slots for an existing key or insertion slot. */
	index = key->val.str->hash & (uint32_t)(dict->alloc_size - 1);
	found_tombstone = false;
	found_slot = false;
	is_insertion = false;
	first_tombstone_index = 0;
	i = index;
	for (n = 0;
	     n < dict->alloc_size;
	     n++, i = (i + 1) & ((uint32_t)dict->alloc_size - 1)) {
		if (dict->key[i].type == NOCT_VALUE_FLOAT) {
			if (!found_tombstone) {
				found_tombstone = true;
				first_tombstone_index = i;
			}

			continue;
		}

		if (dict->key[i].type == NOCT_VALUE_INT) {
			is_insertion = true;
			found_slot = true;
			break;
		}

		if (dict->key[i].val.str->len == key->val.str->len &&
		    dict->key[i].val.str->hash == key->val.str->hash &&
		    strcmp(dict->key[i].val.str->data, key->val.str->data) == 0) {
			is_insertion = false;
			found_slot = true;
			break;
		}
	}

	/* Reuses the first tombstone for insertions, or expands if full. */
	if (found_slot && is_insertion && found_tombstone) {
		i = first_tombstone_index;
	} else if (!found_slot) {
		if (found_tombstone) {
			i = first_tombstone_index;
			is_insertion = true;
		} else {
			goto expand_phase;
		}
	}

	/* Writes the entry directly when thread-local, or publishes when shared. */
	if (!dict->shared) {
		dict->value[i] = *val;
		if (is_insertion) {
			dict->key[i] = *key;
			dict->size++;
		}

		rt_gc_dict_write_barrier(env, dict, key);
		rt_gc_dict_write_barrier(env, dict, val);
	} else {
		/* Writes the value under SeqLock before publishing the key. */
		increment_dict_seqlock(env, dict);
		dict->value[i] = *val;
		increment_dict_seqlock(env, dict);

		rt_gc_dict_write_barrier(env, dict, val);

		if (is_insertion) {
			dict->size++;
			rt_gc_dict_write_barrier(env, dict, key);
			atomic_store_release_ptr((void **)&dict->key[i].val.str, key->val.str);
			atomic_store_release_int(&dict->key[i].type, NOCT_VALUE_STRING);
		}

		sub_dict_write_unlock(env, dict);
	}

	/* Ensures remember-set barriers are recorded for both key and value. */
	rt_gc_dict_write_barrier(env, dict, key);
	rt_gc_dict_write_barrier(env, dict, val);

	/* Succeeded: the entry was written or inserted. */
	return true;

expand_phase:
	/* Releases the write lock before expand_dict() reacquires it and may GC. */
	new_size = dict->alloc_size * 2;
	if (locked) {
		sub_dict_write_unlock(env, dict);
		locked = false;
	}

	ok = expand_dict(env, dict_val, dict, new_size);
	if (!ok)
		return false;

	goto retry;
}

/*
 * Writes or inserts a key-value pair using a pre-hashed C string key.
 */
bool
om_write_dict_with_hash(
	struct rt_env *env,
	struct rt_value *dict_val,
	const char *key,
	size_t len,
	uint32_t hash,
	struct rt_value *val)
{
	struct rt_value s;
	bool ok;

	/* Pins a local slot while constructing the runtime string key. */
	s.type = NOCT_VALUE_INT;
	s.val.i = 0;
	rt_pin_local(env, &s);

	/* Allocates the runtime string key. */
	ok = rt_make_string_with_hash(env, &s, key, len, hash);
	if (!ok) {
		rt_unpin_local(env, &s);
		return false;
	}

	/* Inserts or updates the dictionary entry. */
	ok = om_write_dict(env, dict_val, &s, val);
	if (!ok) {
		rt_unpin_local(env, &s);
		return false;
	}

	rt_unpin_local(env, &s);

	/* Succeeded: the pre-hashed entry was stored. */
	return true;
}

/*
 * Erases an entry from a dictionary by replacing its key with a tombstone.
 */
bool
om_erase_dict_entry(
	struct rt_env *env,
	struct rt_value *dict_val,
	struct rt_value *key)
{
	struct rt_dict *dict;
	struct rt_dict *newer;
	struct rt_value zero;
	size_t index;
	size_t i;
	size_t n;
	bool is_not_found;
	bool locked;
	bool ok;

	/* Ensures the key has a cached hash before probing. */
	rt_cache_string_hash(key->val.str);

retry:
	/* Resolves the current dictionary generation. */
	dict = start_dict_read(env, dict_val);

	/* Selects the thread-local fast path or acquires the shared write lock. */
	if (!dict->shared) {
		if (env != dict->creator) {
			promote_dict_to_shared(env, dict_val);
			goto retry;
		}

		locked = false;
		goto in_place_write_phase;
	}

	ok = add_try_dict_write_lock(env, dict);
	if (!ok)
		goto retry;

	locked = true;

	/* Restarts if a concurrent expander superseded this generation. */
	newer = atomic_load_acquire_ptr((void **)&dict->newer);
	if (newer != NULL) {
		sub_dict_write_unlock(env, dict);
		goto retry;
	}

in_place_write_phase:
	/*
	 * Rejects removal from a frozen dictionary.  The flag is read here, under
	 * the write lock when shared, because Dict.freeze() sets it under the
	 * same lock: a check made before the lock could pass and then let the
	 * write land after the freeze returned.
	 */
	if (dict->is_frozen) {
		if (locked)
			sub_dict_write_unlock(env, dict);

		rt_error(env, N_TR("Dictionary is frozen."));
		return false;
	}

	/* Probes open-addressed slots for the matching key. */
	index = key->val.str->hash & (uint32_t)(dict->alloc_size - 1);
	is_not_found = true;
	i = index;
	for (n = 0;
	     n < dict->alloc_size;
	     n++, i = (i + 1) & ((uint32_t)dict->alloc_size - 1)) {
		if (dict->key[i].type == NOCT_VALUE_FLOAT)
			continue;

		if (dict->key[i].type == NOCT_VALUE_INT)
			break;

		if (dict->key[i].val.str->len == key->val.str->len &&
		    dict->key[i].val.str->hash == key->val.str->hash &&
		    strcmp(dict->key[i].val.str->data, key->val.str->data) == 0) {
			is_not_found = false;
			break;
		}
	}

	/* Unlocks and reports failure if the key was not present. */
	if (is_not_found) {
		if (locked)
			sub_dict_write_unlock(env, dict);

		return false;
	}

	/* Marks the slot as a tombstone, using SeqLock when shared. */
	if (!dict->shared) {
		dict->key[i].type = NOCT_VALUE_FLOAT;
		dict->key[i].val.f = 0.0f;
		dict->value[i].type = NOCT_VALUE_INT;
		dict->value[i].val.i = 0;
		dict->size--;
	} else {
		memset(&zero, 0, sizeof(zero));
		increment_dict_seqlock(env, dict);
		dict->value[i] = zero;
		increment_dict_seqlock(env, dict);

		atomic_store_release_int(&dict->key[i].type, NOCT_VALUE_FLOAT);
		dict->size--;

		sub_dict_write_unlock(env, dict);
	}

	/* Succeeded: the dictionary entry was erased. */
	return true;
}

/*
 * Makes a shallow copy of a dictionary.
 */
bool
om_copy_dict(
	struct rt_env *env,
	struct rt_value *dst,
	struct rt_value *src)
{
	struct rt_dict *d;
	struct rt_dict *s;
	size_t size;
	size_t i;

	/* Samples the source capacity. */
	s = start_dict_read(env, src);

retry:
	/* Allocates the destination dictionary with the sampled capacity. */
	size = s->alloc_size;
	d = rt_gc_alloc_dict(env, size);
	if (d == NULL)
		return false;

	/*
	 * Roots the destination before re-reading src because allocation
	 * may have moved s during a GC cycle.
	 */
	dst->type = NOCT_VALUE_DICT;
	dst->val.dict = d;

	/*
	 * Re-resolves the source dictionary. This may park at a safepoint
	 * where another thread runs a GC that moves the destination, so the
	 * destination is re-loaded from its root as well.
	 */
	s = start_dict_read(env, src);
	d = follow_dict_pointer(env, dst);

	/*
	 * Starts over if another thread expanded the source meanwhile,
	 * because the entries are copied slot by slot.
	 */
	if (s->alloc_size != size)
		goto retry;

	/* Copies the active entries. */
	for (i = 0; i < size; i++) {
		/*
		 * Keeps tombstones, because an entry stays at its source slot
		 * and may be reachable only by probing past an erased one.
		 */
		if (s->key[i].type == NOCT_VALUE_FLOAT) {
			d->key[i].type = NOCT_VALUE_FLOAT;
			d->key[i].val.f = 0.0f;
			continue;
		}

		/* Skips empty slots. */
		if (s->key[i].type != NOCT_VALUE_STRING)
			continue;

		d->key[i] = s->key[i];
		d->value[i] = s->value[i];
		d->size++;

		rt_gc_dict_write_barrier(env, d, &d->key[i]);
		rt_gc_dict_write_barrier(env, d, &d->value[i]);
	}

	/* Succeeded: the copied dictionary is stored in dst. */
	return true;
}

/*
 * Merges two dictionaries into a newly allocated destination dictionary.
 */
bool
om_merge_dict(
	struct rt_env *env,
	struct rt_value *dst,
	struct rt_value *src1,
	struct rt_value *src2)
{
	struct rt_dict *d;
	struct rt_dict *s1;
	struct rt_dict *s2;
	struct rt_dict *sn;
	size_t src1_size;
	size_t src2_size;
	size_t dst_size;
	size_t i;
	size_t j;
	size_t k;
	size_t index;
	bool is_insert;

	/* Samples both source dictionaries to size the merged table. */
	start_dict_read2(env, src1, src2, &s1, &s2);

retry:
	src1_size = s1->size;
	src2_size = s2->size;

	/* Reserves a power-of-two capacity keeping load factor under 75 percent. */
	dst_size = 1;
	while (dst_size - dst_size / 4 < src1_size + src2_size) {
		if (dst_size > SIZE_MAX / 2) {
			rt_out_of_memory(env);
			return false;
		}

		dst_size *= 2;
	}

	/* Allocates the destination dictionary. */
	d = rt_gc_alloc_dict(env, dst_size);
	if (d == NULL)
		return false;

	/* Roots the destination before re-reading both sources after allocation. */
	dst->type = NOCT_VALUE_DICT;
	dst->val.dict = d;

	/*
	 * Re-reading the sources may park at a safepoint where another
	 * thread runs a GC that moves the destination, so the destination
	 * is re-loaded from its root as well.
	 */
	start_dict_read2(env, src1, src2, &s1, &s2);
	d = follow_dict_pointer(env, dst);

	/* Starts over if the sources grew beyond the reserved capacity. */
	if (dst_size - dst_size / 4 < s1->size + s2->size)
		goto retry;

	/* Inserts entries from src1 followed by src2, overwriting duplicates. */
	for (i = 0; i < 2; i++) {
		if (i == 0) {
			sn = s1;
		} else {
			sn = s2;
		}

		for (j = 0; j < sn->alloc_size; j++) {
			if (sn->key[j].type != NOCT_VALUE_STRING)
				continue;

			is_insert = true;
			index = sn->key[j].val.str->hash & (uint32_t)(d->alloc_size - 1);
			for (k = index;
			     k != ((index - 1 + d->alloc_size) & (d->alloc_size - 1));
			     k = (k + 1) & ((uint32_t)d->alloc_size - 1)) {
				if (d->key[k].type != NOCT_VALUE_STRING)
					break;

				if (d->key[k].val.str->len == sn->key[j].val.str->len &&
				    d->key[k].val.str->hash == sn->key[j].val.str->hash &&
				    strcmp(d->key[k].val.str->data, sn->key[j].val.str->data) == 0) {
					is_insert = false;
					break;
				}
			}

			d->value[k] = sn->value[j];
			if (is_insert) {
				d->key[k] = sn->key[j];
				d->size++;
			}

			rt_gc_dict_write_barrier(env, d, &d->key[k]);
			rt_gc_dict_write_barrier(env, d, &d->value[k]);
		}
	}

	/* Succeeded: the merged dictionary is stored in dst. */
	return true;
}

/*
 * ===========================================================================
 *  Identity
 * ===========================================================================
 */

/*
 * Checks whether two values of a reference type refer to the same object.
 *
 * An array or dictionary that has grown is a chain of generations, and two
 * references to it may hold the addresses of different ones.  A chain never
 * branches, so both refer to the same object exactly when the newest
 * generation of one is reached from the other.
 *
 * The two newest generations are not compared, because another thread may
 * expand the object between the two walks.  The walk from b still passes the
 * generation that was the newest one of a.  There must be no safepoint in
 * between, or a collection moves the generations.
 *
 * This needs b not to refer to a generation newer than the end of the first
 * walk.  It holds because a slot gets the address of a newer generation only
 * from the GC, while all threads are stopped.
 */
bool
om_is_same_object(
	struct rt_env *env,
	struct rt_value *a,
	struct rt_value *b)
{
	struct rt_array *arr_end;
	struct rt_array *arr;
	struct rt_dict *dict_end;
	struct rt_dict *dict;

	/* Compares the types first, and then the addresses themselves. */
	if (a->type != b->type)
		return false;
	if (a->val.obj == b->val.obj)
		return true;

	/* Looks for the newest generation of a container in the other chain. */
	if (a->type == NOCT_VALUE_ARRAY) {
		arr_end = follow_array_pointer(env, a);
		arr = atomic_load_acquire_ptr((void **)&b->val.arr);
		while (arr != NULL && arr != arr_end)
			arr = atomic_load_acquire_ptr((void **)&arr->newer);

		return arr != NULL;
	} else if (a->type == NOCT_VALUE_DICT) {
		dict_end = follow_dict_pointer(env, a);
		dict = atomic_load_acquire_ptr((void **)&b->val.dict);
		while (dict != NULL && dict != dict_end)
			dict = atomic_load_acquire_ptr((void **)&dict->newer);

		return dict != NULL;
	}

	/* Reports that other objects have a single address. */
	return false;
}

/*
 * ===========================================================================
 *  GC
 * ===========================================================================
 */

/*
 * Enters a stop-the-world GC section or joins a nested collection.
 */
bool
om_enter_gc(
	struct rt_env *env,
	int gc_level)
{
	bool nested;

	/*
	 * Enters STW on a top-level collection, or skips redundant lower-level
	 * collections when already executing inside an outer GC.
	 */
	nested = check_if_nested_gc(env);
	if (!nested) {
		enter_safepoint(env);
		promote_to_stw_executor(env);
		ensure_all_threads_reach_safepoints(env);
	} else {
		if (gc_level <= env->vm->gc_level)
			return false;
	}

	/* Records the active collection level and increments the nesting count. */
	env->vm->gc_level = gc_level;
	increment_gc_in_progress_count(env);

	/* Succeeded: caller should execute the requested GC pass. */
	return true;
}

/*
 * Leaves a GC section and exits stop-the-world when at the top level.
 */
void
om_leave_gc(
	struct rt_env *env)
{
	bool nested;

	/* Decrements the nesting count and exits STW when returning to top level. */
	decrement_gc_in_progress_count(env);
	nested = check_if_nested_gc(env);
	if (!nested) {
		env->vm->gc_level = 0;
		demote_from_stw_executor(env);
		leave_safepoint(env);
		synchronize_safepoints(env);
	}
}

/*
 * ===========================================================================
 *  Safepoint
 * ===========================================================================
 */

/*
 * Polls for any pending stop-the-world safepoint request.
 */
void
om_safepoint(
	struct rt_env *env)
{
	synchronize_safepoints(env);
}

/*
 * ===========================================================================
 *  Other
 * ===========================================================================
 */

/*
 * Registers a newly attached thread environment as in-flight.
 */
void
om_init_env(
	struct rt_env *env)
{
	leave_safepoint(env);
	synchronize_safepoints(env);
}

/*
 * Marks the current thread as parked in a blocking native region.
 */
void
om_enter_blocking(
	struct rt_env *env)
{
	enter_safepoint(env);
}

/*
 * Returns the current thread from a blocking native region to execution.
 */
void
om_leave_blocking(
	struct rt_env *env)
{
	leave_safepoint(env);
	synchronize_safepoints(env);
}

/*
 * Parks every other thread and keeps the world stopped.
 */
void
om_stop_threads(
	struct rt_env *env)
{
	/*
	 * Leaves the in-flight set first, so that a thread waiting as the
	 * STW executor can finish, then waits for all threads to park.
	 */
	if (env->is_in_flight)
		enter_safepoint(env);
	promote_to_stw_executor(env);
}

/*
 * Ends the stop-the-world section started by om_stop_threads().
 */
void
om_resume_threads(
	struct rt_env *env)
{
	demote_from_stw_executor(env);
	leave_safepoint(env);
}

/*
 * ============================================================================
 *  Memory Ordering Memo
 * ============================================================================
 *
 *  Atomic operations are safely wrapped in our local helper functions, so you
 *  should generally use them. However, here is a quick conceptual primer on the
 *  memory ordering used in this runtime.
 *
 *  In short:
 *   - The side sending a flag/publishing data uses "release".
 *   - The side receiving a flag/observing data uses "acquire".
 *
 *  Release Ordering (Store-Release):
 *
 *   - Guarantees that all preceding reads and writes are serialized and
 *     visible BEFORE this store operation. They cannot be reordered after it.
 *
 *   - x86 (TSO): Compiles to a standard move/store instruction. No extra
 *     hardware fence is required because x86 inherently disallows Store-Store
 *     and Load-Store reordering.
 *
 *   - ARM / RISC-V: Emits a write fence (e.g., 'dmb ishst') before the store,
 *     or utilizes a specialized store-release instruction (e.g., 'stlr').
 *
 *  Acquire Ordering (Load-Acquire):
 *
 *   - Guarantees that all subsequent reads and writes are serialized and
 *     executed AFTER this load operation. They cannot be reordered before it.
 *
 *   - x86 (TSO): Compiles to a standard move/load instruction. No extra
 *     hardware fence is required because x86 inherently disallows Load-Load
 *     and Store-Load reordering.
 *
 *   - ARM / RISC-V: Emits a read fence (e.g., 'dmb ish') after the load,
 *     or utilizes a specialized load-acquire instruction (e.g., 'ldar').
 *
 * ============================================================================
 */

/*
 * Freezes a dictionary so subsequent writes and erasures are rejected.
 */
bool
om_freeze_dict(
	struct rt_env *env,
	struct rt_value *dict_val)
{
	struct rt_dict *dict;
	struct rt_dict *next;
	struct rt_dict *newer;
	bool locked;

	/* Follows forwarding pointers to the latest dictionary generation. */
	dict = atomic_load_acquire_ptr((void **)&dict_val->val.dict);
	next = atomic_load_acquire_ptr((void **)&dict->newer);
	while (next != NULL) {
		dict = next;
		next = atomic_load_acquire_ptr((void **)&dict->newer);
	}

	/* Marks the dictionary frozen, synchronizing with writers when shared. */
	if (dict->shared) {
		for (;;) {
			locked = add_try_dict_write_lock(env, dict);
			if (locked) {
				/* Re-follows if a concurrent copy-publish superseded dict. */
				newer = atomic_load_acquire_ptr((void **)&dict->newer);
				if (newer == NULL)
					break;

				sub_dict_write_unlock(env, dict);
			} else {
				/*
				 * The holder may be expanding the dictionary and
				 * collecting with the lock held, waiting for this
				 * thread to reach a safepoint.
				 */
				synchronize_safepoints(env);
			}

			/* Re-follows the root because a collection may have moved dict. */
			dict = follow_dict_pointer(env, dict_val);
		}

		dict->is_frozen = true;
		sub_dict_write_unlock(env, dict);
	} else {
		dict->is_frozen = true;
	}

	/* Succeeded: the dictionary is now frozen. */
	return true;
}
