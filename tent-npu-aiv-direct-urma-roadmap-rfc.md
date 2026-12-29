# [RFC]: AI Vector Core Direct-Drive URMA Data Plane for the NPU UB Transport (TENT)

### Summary.

This RFC proposes a **vector-core direct-drive URMA data plane** for TENT's existing NPU UB transport. Today every one-sided NPU transfer is submitted by the host through the transport's native engine boundary and executed by AICPU-scheduled device kernels; the CPU-side UB transport keeps the host on the data path by design. Neither path lets a device kernel drive the UB URMA engine itself. The proposed data plane moves WQE assembly, SQ doorbell and CQE reclamation into AI Vector (AIV) cores, so the host only uploads a descriptor array and launches one kernel per batch.

**New features**

* **Device-side one-sided API for compute/communication fusion** — a header-only, zero-link API (single `put`/`get`, list variants, three-stage issue → publish → drain, queries, write-with-reduce) that a compute kernel can call directly.
* **Batched submission and batched completion** — one descriptor upload plus one launch per batch (up to 65536 descriptors digested in an in-kernel round loop), one doorbell per batch, and one fenced CQE per batch instead of one completion per work request.
* **Multi-core / multi-jetty concurrency** — exclusive-jetty and shared-jetty modes with deterministic SQ slicing, leader-only commit and an atomic-free cross-core barrier.
* **Direct-drive channel lifecycle** — per-jetty channel sets with a READY gate, a device channel table exported as kernel arguments with snapshot and health semantics, and a generation-aware endpoint store, following the envelope and endpoint-store pattern already proven by the CPU UB transport.
* **Token/handle-based remote addressing** — typed address query for direct-drive transfers plus an optional direct-access path that uses a mapped device address and issues no work request at all.
* **Cancellation and device-side observability** — best-effort cancellation semantics (the NPU path can today only abort a route by disconnecting on timeout) and segmented device-side timing surfaced through TENT metrics.

**Key technical points**

* Frozen channel / SQ / CQ / WQE / CQE ABI as a single source of truth, with device-side magic and version checks plus compile-time layout assertions.
* Per-batch single CQE: relax-ordered silent work requests with a strong-ordered fenced batch tail; batched CQE reclamation with a hard device-side timeout so a kernel always returns a status.
* Two doorbell paths — a scalar producer-index write, and a 128B direct-WQE window with a write-order fence.
* Slice / attempt / completion token state machine reused from the CPU UB transport for all-or-nothing submit, retries and best-effort cancellation.
* Device kernel build and packaging with the ASC toolchain, a host launcher owning context / stream / binary / kernel arguments, optional-dependency loading, and vendor-factory mock injection for tests.

---

### Motivation.

TENT currently reaches UB through two transports with different shapes:

* **NPU UB transport** (`mooncake-transfer-engine/tent/src/transport/ascend`, loader key `transports/ascend_direct/enable`). A single native engine wrapper is the only boundary; it exposes initialize / register / deregister / async transfer / status / disconnect. There is no bootstrap envelope and no endpoint object: local engine names are published in the segment's device attributes, the remote address is a bare virtual address, and the connection is created lazily on the first transfer. Transfers are grouped onto per-engine thread pools and completed by polling per-request status with a short poll cache. There is no cancellation API — a timeout aborts the whole route by disconnecting — and `supportNotification()` is false. Capabilities cover host and device combinations and there is no staging path.
* **CPU UB transport** (`mooncake-transfer-engine/tent/src/transport/ub`, loader key `transports/ub/enable`). The native boundary is a pure-virtual URMA adapter with opaque, reference-counted handles (context, completion queue, local/remote segment, jetty) and a mock injection point. Connection setup uses a dedicated bootstrap envelope (protocol version, EID, jetty ids and uasids, endpoint and segment generation, capabilities, reply message), a prepare → bootstrap RPC → bind sequence with strict validation, and an endpoint state machine whose generation is monotonic so a failed incarnation can only retire. Memory is registered per context and published as schema- and ABI-validated segment descriptors in the buffer's transport attributes, with a generation-keyed import cache. Completion comes from posting and polling workers over the completion queue, driven by a slice / attempt / completion token state machine with best-effort cancellation and a commit linearization point. Teardown quiesces each jetty before reset and delete, and keeps resources alive on failure so shutdown can be retried.

Both paths keep the host on the data path for every submission, and the NPU path additionally pays a fixed per-operation cost through the AICPU-scheduled device side. That cost dominates for fine-grained, high-frequency KV-cache transfers, and it makes compute/communication fusion impossible: a compute kernel cannot issue its own transfer.

Recent Ascend generations (950/960 class) expose AI Vector (AIV) cores that can drive the UB URMA engine directly from device code — assemble work requests in on-core buffers, write them into the submission ring, ring the doorbell, and reclaim completions — with no host involvement and no per-operation kernel launch. This roadmap tracks the work to add that capability as a new data plane inside the existing NPU UB transport, reusing the CPU UB transport's proven object model for the parts the NPU path does not have today (connection envelope, endpoint lifecycle, token state machine, teardown ordering).

In this roadmap, vector-core direct-drive focuses on five goals:

1. **Host off the data path** — one descriptor upload plus one kernel launch per batch, instead of per-request host submission.
2. **Batched publish, batched completion** — one doorbell per batch and one completion per batch, instead of one doorbell and one completion per work request.
3. **Compute/communication fusion** — a header-only, zero-link device-side one-sided API that a compute kernel can call directly.
4. **Unchanged TENT contract** — all-or-nothing submit, slice/attempt state machine, cancellation, retry, timeout and metrics semantics stay the same for upper layers; the AICPU and host paths remain the fallback.
5. **Measurable** — device-side segmented timing so that "submit-bound" and "link-bound" can be told apart.

Non-goals: replacing the existing AICPU / host data planes, and multi-node RoCE direct-drive (kept as a reserved protocol slot).

---

### Proposed Change.

#### Roadmap Summary

| Track | Goal | Tracking Sub-Issue / Reference |
| --- | --- | --- |
| **1. Device-Side Primitives & Channel ABI** | Land a header-only one-sided device API (scalar + multi-thread vector execution spaces) over a frozen channel/SQ/CQ/WQE/CQE ABI, with deferred batching, single-doorbell publish, blocking drain, queries and write-with-reduce. | TBD |
| **2. Batched Submission & Completion Pipeline** | One descriptor upload + one launch per batch (up to 65536 descriptors, in-kernel round loop), per-batch single CQE completion, batched CQE reclamation, hard device-side timeout, per-slot error flag and stream-ordered host completion. | TBD |
| **3. Multi-Core & Multi-Jetty Concurrency** | Exclusive-jetty and shared-jetty modes (cores > jettys) with deterministic SQ slicing, leader-only commit, generation-based cross-core barrier, and batch-size rules that keep the rings safe. | TBD |
| **4. Channel Lifecycle & Control Plane** | Add what the NPU path lacks today — a dedicated bootstrap envelope, per-jetty channel sets with a READY gate, device channel table export with snapshot/health semantics, generation-aware endpoint store and ordered teardown — following the CPU UB transport's pattern. | TBD |
| **5. Memory Registration & Address Exchange** | Extend the current "local engine index plus bare remote address" publication with token/handle-based remote addressing, typed address query with base-address semantics, an optional direct-access (mapped address) track, and pre-dispatch interval/type validation. | TBD |
| **6. TENT Runtime Integration** | Wire the new data plane into the existing NPU UB transport: transfer-argument anchor, validated config keys, capability/selector position, cancellation and notification decisions, device-kernel build and packaging, optional-dependency loading, mock injection and loopback tests. | TBD |
| **7. Observability, Validation & Hardening** | Device-side segmented timing exposed through TENT metrics, correctness harness, closing known platform limits (lane dispatch, batch size, read direction), and performance gates against the AICPU path. | TBD |

```mermaid
flowchart TD
    R["Vector-core direct-drive roadmap"] --> T1["Track 1: Device primitives & channel ABI"]
    R --> T2["Track 2: Batched submit & completion"]
    R --> T3["Track 3: Multi-core / multi-jetty"]
    R --> T4["Track 4: Channel lifecycle & control plane"]
    R --> T5["Track 5: Memory & address exchange"]
    R --> T6["Track 6: TENT runtime integration"]
    R --> T7["Track 7: Observability & hardening"]
    T1 -. "publish / drain contract" .-> T2
    T2 -. "per-jetty channel table" .-> T3
    T4 -. "channel contexts + READY gate" .-> T1
    T5 -. "token / mapped-address resolution" .-> T1
    T6 -. "config, packaging, cancellation" .-> T4
    T7 -. "timing slots, limits, gates" .-> T2
```

#### Architecture

```mermaid
flowchart TB
  subgraph RT["TENT runtime (contract unchanged)"]
    TE["TransferEngineImpl<br/>direct path, staging fallback"]
    SEL["TransportSelector<br/>capability matrix, policy order"]
    CP["ControlPlane<br/>bootstrap envelope + RPC"]
    TOPO["Topology<br/>NIC type + device attrs"]
    SEG["Segment / BufferDesc<br/>transport_attrs"]
  end

  subgraph NPU["Existing NPU UB transport (engine-backed, AICPU data plane)"]
    POOL["Per-engine thread pools<br/>group submit, poll cache, timeouts"]
    ENG["Native engine boundary<br/>register / transfer / status / disconnect"]
    LC["Local copy engine<br/>streams, async memcpy, D2H flag"]
    SHM["Shared host mapper<br/>imported memfd to local copy"]
  end

  subgraph NEW["New: vector-core direct-drive data plane"]
    CH["Channel manager<br/>per-jetty channel set, READY gate, health"]
    BUF["Buffer metadata<br/>token / handle exchange, typed address query"]
    TOK["Slice / attempt / completion tokens<br/>all-or-nothing submit, retry, cancel"]
    LNCH["Device launcher<br/>ACL context/stream, binary load, kernel args"]
  end

  subgraph DEV["Device: AI Vector (AIV) cores"]
    ENT["Kernel entries<br/>mode x direction x batch"]
    DISP["Protocol dispatch<br/>URMA / direct access / reserved"]
    subgraph PRIM["Direct-drive primitives (header-only, zero link)"]
      CTX["Context hoist<br/>SQ/CQ ctx, MR table, cursors"]
      FILL["WQE assembly in on-core buffer<br/>per lane, zero GM in VF"]
      DMA["Bulk buffer to SQ DMA<br/>32BB bursts, wrap split"]
      DB["Head commit + one doorbell<br/>scalar PI / 128B DWQE window"]
      POLL["Batched CQE reclaim<br/>probe + block copy, 50ms guard"]
      RED["Write-with-reduce<br/>SUM / MAX / MIN"]
    end
    DIR["Direct-access copy<br/>mapped address load/store, no WQE"]
  end

  subgraph HW["UB / URMA hardware"]
    SQ["SQ ring: 64B WQEBB, owner bit"]
    CQR["CQ ring: 64B CQE"]
    DBR["Doorbell register"]
    FAB["UB fabric to remote device memory"]
  end

  subgraph CPUUB["Existing CPU UB transport (pattern source)"]
    ENV["Bootstrap envelope + bind validation"]
    EPS["Endpoint store, generation, quarantine"]
    ADP["Pure-virtual URMA adapter, opaque handles"]
    QUI["Per-jetty quiesce before teardown"]
  end

  TE --> SEL --> POOL
  POOL --> ENG
  POOL --> LC
  SHM --> LC
  CP --> CH
  SEG --> BUF
  CH --> LNCH
  BUF --> LNCH
  TOK --> LNCH
  LNCH --> ENT
  ENT --> DISP
  DISP --> PRIM
  DISP --> DIR
  CTX --> FILL --> DMA --> DB --> POLL
  FILL --> RED
  DMA --> SQ
  DB --> DBR
  POLL --> CQR
  SQ --> FAB
  CQR --> POLL
  DIR --> FAB
  ENV -. "envelope shape" .-> CH
  EPS -. "generation / quarantine" .-> CH
  ADP -. "opaque handle boundary" .-> BUF
  QUI -. "teardown ordering" .-> CH
```

#### Track 1. Device-Side One-Sided Primitives & Channel ABI

* **Header-only, zero-link device API**: two mirrored execution spaces — a vector-core scalar path and a multi-thread vector path — that never share function bodies; the API only covers transfer semantics and takes a channel context or a mapped address as input (no rank/topology routing, no init/teardown entry points).
* **Frozen channel ABI as the single source of truth**: 256B channel entity resident in device memory, 128B SQ/CQ contexts, 48B SQE / 16B SGE / 64B CQE, 64B WQEBB, owner-bit flip as the validity criterion, magic word plus ABI version verified on the device side, and layout assertions so any drift fails at compile time rather than corrupting WQE/CQE parsing.
* **Core primitives**: single `put`/`get`, `PutList`/`GetList`, three-stage async (`IssueList` → `Publish` → `Drain`), deferred batching flag, `QueryOutstanding` / `QueryChannelInfo` / `QueryError`, remote MR-table pointer resolution, and write-with-reduce (SUM/MAX/MIN over the supported data types, scalar path only).
* **Two doorbell paths**: scalar producer-index write for the scalar path; a 128B DWQE window at `db - 0x80` with a write-order fence and cache-line invalidation for the multi-thread path.
* **Device status model**: nine codes (OK / invalid-argument / alignment / busy / timeout / not-ready / not-supported / remote-fault / fatal), parameter validation before any hardware access, and frozen-signature `not-supported` stubs for the sparse, gather/scatter, fence, quiet, inline, signal and atomic families so the interface set does not change later.

#### Track 2. Batched Submission & Completion Pipeline

* **One upload, one launch**: the host uploads the descriptor array once and launches once; the kernel digests up to 65536 descriptors in an in-kernel round loop (chunked beyond that), replacing per-request host submission and collapsing hundreds of launches into one.
* **Publish pipeline**: per-core context hoist (channel, SQ/CQ contexts, MR table, cursors read once), a single bulk copy of the round's descriptors into the on-core buffer, per-lane WQE assembly with zero global-memory access inside the vector function, one bulk buffer→SQ DMA split at 32BB (2KB) bursts with wrap-around handling, then head commit followed by a single doorbell — program order guarantees the NIC sees the head before the doorbell.
* **Per-batch single CQE**: preceding WQEs are relax-ordered and silent; only the batch-tail WQE is strong-ordered with fence and CQE, so one CQE means the whole batch has landed. The expected-CQE counter is packed with the producer cursor; the CQ producer index stays owned by the NIC.
* **Batched reclamation**: one 64-bit probe for owner and entry index, then a block copy of up to 128 CQEs into the on-core buffer with adaptive fallback to scalar polling; cursors are reclaimed even on CQE errors so the CQ cannot stall; a 50 ms wall-clock guard guarantees the kernel always returns with a status instead of hanging.
* **Host completion and error surfacing**: a per-slot error flag written by the kernel plus a stream-ordered completion flag copied back to the host, replacing per-request status polling on this path; a single 64B scalar parameter structure shared by host and device as the ABI source of truth; eight kernel entry points (mode × direction × batch) behind one dispatch body with protocol dispatch inside the kernel.

#### Track 3. Multi-Core & Multi-Jetty Concurrency

* **Exclusive mode**: one jetty per core (grid size equals the number of channels, up to 32), channel table indexed by block index.
* **Shared mode**: cores > jettys, grouped by `ceil(cores / jettys)`; each core fills its own contiguous SQ slice so the used range has no holes; only the group leader commits the head, rings the doorbell and polls the CQ.
* **Cross-core barrier without atomics**: the core has no atomic exchange returning the old value, so a host-allocated 4KB buffer carries an arrive/go generation protocol, zeroed before every launch; a barrier wait is capped at 50 ms and returns timeout rather than deadlocking when a core is not dispatched.
* **Batch-size rules**: per-round count is `min(SQ depth, lanes, CQ depth)` with at least one empty slot reserved; tail rounds run partial batches; lane tiers (8/32/64/128) must match launch bounds and grid dimensions exactly.
* **Backlog**: automatic selection between exclusive and shared mode from the cores/jettys ratio and measured throughput.

#### Track 4. Channel Lifecycle & Control Plane

Baseline today: the NPU path has no envelope, no endpoint object and no generation — engine names are published in segment device attributes and the connection is created lazily on first use. Direct-drive needs an explicit, per-jetty channel lifecycle, so this track adds one by following the CPU UB transport's pattern.

* **Dedicated bootstrap envelope** (do not reuse the existing RDMA / UB envelopes): protocol version, endpoint identity (address type, location type, device ids, EID), jetty ids, channel count, engine kind, endpoint/segment generation, capability list and reply message, with version-checked serialization and a non-empty reply treated as handshake failure.
* **Channel-set creation per jetty after the exchange, with a READY gate**: device channel contexts are only usable once the native handshake reports the whole batch ready; the socket role is derived deterministically from the endpoint key so both peers agree without negotiation, and the passive side keeps a handshake driver running.
* **Device channel table export**: one device address per jetty, passed as a kernel scalar argument; snapshot semantics (invalid after channel rebuild); a health bit with last status/substatus, and unhealthy channels stop exporting pointers.
* **Generation-aware endpoint store with quarantine**: a failed incarnation can only retire, never reconnect; retire → fence → drain → destroy ordering with a no-more-DMA fence before any buffer release, and resources kept alive when teardown fails so shutdown can be retried.
* **Fallback**: when no direct-drive channel is available (host endpoint, unsupported direction, capability gap), fall back to the existing AICPU / host data plane without changing the transport contract.

#### Track 5. Memory Registration & Address Exchange

Baseline today: the NPU path publishes only a local engine index in the buffer's transport attributes (host buffers additionally publish a shared-memory path) and addresses the peer with a bare virtual address — there is no remote key or handle exchange. Direct-drive addressing needs explicit, validated remote addressing.

* **Token/handle-based remote addressing**: registration produces a token (id plus value) carried in the remote memory-registration table, exchanged during connect and validated before dispatch; the direct-access track additionally exports a share handle that the peer imports and maps into a locally usable device address.
* **All address exchange converged into connect**: remote registration intervals and share handles exchanged in one bidirectional round trip, with a strict order — record the peer's intervals first, then import and map handles; imports are cached with a generation-keyed entry and stale generations are released lazily.
* **Typed address query**: message-semantics remote address for the URMA path, locally mapped device address for the direct-access path, plus a base-address query (remote address = 0) so applications need no out-of-band address exchange.
* **Pre-dispatch validation**: interval coverage, memory-type match and mapped-window containment before anything reaches the device; deregistration is refused while peers still hold imports.
* **Direct-access path**: no WQE, no doorbell, no channel state — tiled buffer copies on the scalar path and lane-striped direct load/store on the multi-thread path, so multiple cores need no mutual exclusion.

#### Track 6. TENT Runtime Integration

* **Data plane inside the existing NPU UB transport**: no new transport type or NIC type is required; the transport keeps its loader condition and capabilities, and selects the direct-drive path per request. The underlying engine's transfer arguments already reserve a direct-drive flag, a memory-type selector, a compute-mode selector and a block dimension, which gives an immediate integration anchor.
* **Validated config keys**: new keys under the existing `transports/ascend_direct/` namespace (direct-drive enable, jetty count, cores, lanes, batch, chunk size, device-side and slice timeouts, device filter), parsed with the same strictness as `transports/ub/*` — negative and out-of-range values rejected instead of silently wrapping, defaults documented.
* **Batch contract**: all-or-nothing submit, reuse of the slice/attempt/completion token state machine, best-effort cancellation with a commit linearization point before the device boundary, mapping of per-batch completions onto TENT tokens, a single source of truth for timeouts, and quarantine on failure.
* **Notifications**: both existing paths return `supportNotification() == false`; decide whether a single-sided flag write can be exposed here, and keep the engine fallback for notification when it cannot.
* **Device kernel build and packaging**: vector-core binaries built with the ASC/ccec toolchain, a host launcher owning ACL context, stream, binary load and kernel arguments, an install layout that does not register vector kernels as AICPU operators, and optional-dependency loading with symbol fallback and graceful degradation when the toolchain or device generation is unavailable.
* **Mock injection and tests**: extend the existing vendor-factory injection point and the mock ACL stub with a loopback direct-drive path and fault injection for post / drain / fence / handshake failures, keeping normal builds unchanged.

#### Track 7. Observability, Validation & Hardening

* **Device-side segmented timing**: issue / completion / assemble / doorbell plus doorbell sub-stages, one cache-line-isolated slot group per block, status accumulated by bitwise OR across chunks; surfaced through TENT metrics so submit-bound and link-bound cases are distinguishable.
* **Correctness harness**: position-dependent patterns on both ends, `put` verified by the data owner and `get` verified by the initiator.
* **Known limits to close**: only two warps observed at the 128-lane tier; single batches above 64 descriptors trigger a launch timeout; the read direction needs on-hardware regression; cross-core absolute timestamps are not comparable across chunks; same-device multi-engine pool constraints.
* **Performance gates**: immediate vs deferred vs batch modes, submit-bound vs link-bound classification, and parity comparison against the existing AICPU data plane.

#### Functional Sequence

```mermaid
sequenceDiagram
  autonumber
  participant App as Upper layer (engine / connector)
  participant X as NPU UB transport (TENT)
  participant E as Native engine boundary
  participant L as Device launcher
  participant K as AIV kernel (vector core)
  participant N as UB URMA NIC

  Note over App,N: Phase 1 - baseline registration and publication
  App->>X: install / addMemoryBuffer
  X->>E: register memory, publish engine names in segment device attrs

  Note over App,N: Phase 2 - direct-drive channel setup
  X-->>App: bootstrap envelope (EID, jetty ids, engine kind, generation, caps)
  X->>E: create channel set per jetty, drive handshake to READY
  X->>X: exchange remote intervals + share handles, import/map, build channel table

  Note over App,N: Phase 3 - batched submission
  App->>X: submitTransferTasks(batch, requests)
  X->>X: plan slices, validate intervals and memory type, acquire slot
  X->>L: upload descriptor array (H2D, once)
  X->>L: launch(param: channel table, desc addr, counts, err/timing/sync)
  L->>K: dispatch entry (mode x direction x batch)

  K->>K: hoist channel context (SQ/CQ ctx, MR table, cursors)
  K->>K: bulk copy descriptors into on-core buffer
  K->>K: per-lane WQE assembly (batch tail: strong order + fence + CQE)
  K->>N: bulk buffer to SQ DMA, commit head, one doorbell
  N-->>K: batch CQE (fence implies whole batch landed)
  K->>K: batched CQE reclaim, advance cursors, 50ms guard
  K->>X: write error flag / timing slots
  X->>App: stream-ordered completion flag (D2H) drives task status
```

---

### Test Design.

Detailed verification plans are owned by each track's sub-issue and consolidated here across five gates:

1. **Compile & primitive gate (no hardware data path)** — force-instantiate every device API and primitive so the header-only surface cannot rot; device-side parameter-validation unit tests on a single card covering invalid arguments, alignment, unsupported families and channel-not-ready.
2. **Host unit + mock gate** — launcher parameter forwarding and chunking, barrier-buffer reset, channel table and health transitions, token/handle exchange and typed address query, endpoint lifecycle, generation and quarantine handling; vendor-factory and mock-ACL loopback with fault injection for post / drain / fence / handshake failures.
3. **Two-card end-to-end gate** — `put` and `get`, exclusive vs shared jetty, lane tiers, batch sizes, device-to-device and device-to-host targets, correctness with position-dependent patterns; negative cases for unregistered ranges, memory-type mismatch, unmapped windows, unhealthy channels, cancellation races and timeouts, plus fallback to the AICPU path when no direct-drive channel exists.
4. **Performance & parity gate** — immediate / deferred / batch modes, submit-bound vs link-bound classification, and a regression matrix over block sizes and core counts compared against the existing AICPU data plane.
5. **Compatibility gate** — mixed old/new peer versions, bootstrap envelope version mismatch, and behaviour when the ASC toolchain or the required device generation is unavailable.

---

### Feedback Period.

2 weeks.

---

### CC List.

TBD (maintainers of the TENT NPU UB and CPU UB transports).

---

### Any Other Things.

* Parent roadmap: TBD.
* Sub-issues: one per track, to be filed after this RFC is accepted.
* Related design docs: `docs/source/design/transfer-engine/transport/ascend_direct_transport.md`, `docs/source/design/tent/overview.md`, `docs/source/design/tent/transport-selector.md`, `docs/source/design/tent/testing.md`.
* Open questions for the review:
  * Data plane inside the existing NPU UB transport (assumed here) versus a separate transport type.
  * Whether per-batch CQE completion can replace per-request status polling as the completion source on this path.
  * Whether cancellation can be exposed — the NPU path can today only abort a route by disconnecting on timeout.
  * Which notification semantics (single-sided flag write) can be exposed, given that both existing paths return false today.
  * Whether the CPU UB transport should share the new device-side channel and token code, or only the patterns.
  * Target generation scope: 950/960 class vector cores and the required ASC/ccec toolchain level.
* This document is intended to be pasted into the Mooncake RFC issue template (`Changes proposed` body, `[RFC]: ` title prefix, `RFC` label).
