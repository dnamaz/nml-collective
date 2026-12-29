# Custodian — Large Dataset Pipeline

**Status:** Implemented (2026-04-23)
**Created:** 2026-04-23
**Goal:** Make the Custodian usable for real datasets end-to-end — rich typing on ingest, chunked upload, composition from existing hashes, and memory-safe retrieval.

---

## 1. Context

The Custodian currently ingests via a single `POST /ingest` with a 4 MiB body cap and serves via `GET /objects/<hash>` that `malloc`s the full file before writing the socket. The underlying NebulaDisk store already supports N-D shapes and four dtypes (`uint8`, `float32`, `float64`, `text` — see [storage.h:29-33](../edge/storage.h#L29-L33)), but the Custodian's HTTP surface uses only 1-D `float32`.

A sharding manifest exists (8192 floats × 1024 shards ≈ 8M floats, [custodian_agent.c:59-60](../roles/custodian/custodian_agent.c#L59-L60)) but is unreachable from the outside: the 4 MiB request cap caps practical single-upload at ~1M floats, and there's no way to append, compose, or range-read across a manifest.

This plan separates the gaps into five independent changes. Each is mergeable on its own.

---

## 2. Current State vs. Target

| Concern | Today | Target |
|---|---|---|
| Ingest dtype | Hardcoded `STORAGE_DTYPE_FLOAT32` | Caller-selected (`f32`, `f64`, `u8`) |
| Ingest shape | 1-D `[n_floats]`; `features` parsed but discarded | 2-D `[rows, features]` recorded in the object |
| Single-request size | 4 MiB body cap → ~1M f32 | Arbitrary via chunked ingest |
| Compose from existing data | Not possible | Manifest-from-hashes endpoint |
| Full-object GET memory | `malloc(fsz)` per request | Streamed, bounded server buffer |
| Manifest range GET | Returns JSON slice, not data | Transparent cross-shard join |
| Introspection | Worker must fetch object to learn shape | Info endpoint with dtype/shape/total |

---

## 3. Five Changes

### 3.1 Dtype + 2-D shape on `/ingest`

**Body additions** (both optional, safe defaults):

```json
{
  "name": "withholding_train",
  "format": "csv",
  "features": 8,
  "dtype": "f32",
  "data": "..."
}
```

- `dtype` ∈ `{"f32","f64","u8"}`; default `"f32"`. Maps to `STORAGE_DTYPE_*`.
- `features` is already parsed ([custodian_agent.c:797-799](../roles/custodian/custodian_agent.c#L797-L799)) — use it. If `n_values % features == 0`, store as shape `[n_values/features, features]`; otherwise 400.
- **Precision caveat for text ingest**: values are parsed via `strtof` (float32). Requesting `dtype="f64"` on the text path upcasts those float32 values to double on store — it is *not* full f64 precision. Chunked ingest (§3.2) carries raw bytes and is the full-precision path for f64. Text-path u8 validates each value is in `[0, 255]` before casting.

**Why first:** small patch, unblocks Workers that need to know the logical geometry of a dataset without out-of-band agreements.

**Risk:** shards inside a sharded manifest store their own shape today; the manifest does not record the logical shape of the joined dataset. Add `"shape":[rows,features]` to the manifest JSON. Existing manifests without this field keep working as 1-D.

---

### 3.2 Chunked ingest

State machine across three endpoints:

```
POST /ingest/begin
  body: {"name","dtype","features"}            → {"session":"<id>","shard_size":8192}

POST /ingest/chunk?session=<id>&seq=<n>
  body: raw float32 bytes (or CSV/JSON per dtype)
                                               → {"seq":n,"accepted":true,"received_floats":N}

POST /ingest/commit?session=<id>
  body: {}                                     → {"hash":"...","n_samples":N,"status":"pending"}
```

**Semantics:**
- `begin` allocates a session struct (id, name, dtype, features, shard-in-progress buffer, shard hash list, started_at).
- `chunk` appends to the in-progress shard. When it fills to `SHARD_FLOAT_COUNT`, store it, reset buffer, keep going. `seq` is advisory — server rejects out-of-order.
- `commit` flushes any partial trailing shard, builds the manifest from the collected shard hashes, submits **only the manifest** to Sentient (matches current "shards bypass quarantine" model — see `ROLE_CUSTODIAN.md` §1).
- Abandoned sessions time out after `INGEST_SESSION_TTL_S` (default 600 s); timer sweep deletes staged shards.

**Decided:** Sentient approves only at `commit`. Per-chunk approval is rejected — it leaks partial-dataset semantics into the Sentient and forks the shard-approval rule.

**Session storage:** in-memory, fixed array of `MAX_INGEST_SESSIONS` (default 16). When full, reject `begin` with 503. On Custodian restart, in-flight sessions are lost (acceptable — caller retries).

---

### 3.3 Compose from existing hashes

```
POST /ingest/manifest
  body: {"name":"combined","shards":["hash_a","hash_b","hash_c"],"features":N}
                                               → {"hash":"...","status":"pending","composed":true}
```

**Semantics:**
- Each referenced hash must exist and must itself be a leaf shard or a plain data object (not a manifest-of-manifests — flatten one level only).
- All referenced objects must share the same dtype (first sets it; rest must match else 400).
- **Uniform-shard-size constraint**: all but the last referenced shard must have the same element count; the last may be smaller. Violations return 400 with the offending hash. Non-uniform composition would require a `shard_sizes[]` array in the manifest format and a matching range-GET rewrite — TODO if a real use case appears.
- Custodian builds a manifest JSON referencing those hashes, stores it, submits to Sentient as a normal approval.
- Referenced objects are flipped to `ITEM_SHARD` so the manifest's approval cascade re-approves them; their pre-existing approval status is overwritten.
- The manifest is its own approvable unit. Sentient sees only the new hash.

**Use case:** a Worker has produced intermediate tensors (e.g., per-epoch checkpoints) and wants to group them into a single addressable dataset without re-uploading.

---

### 3.4 Streamed full-object GET

Replace the `malloc(fsz) → fread → send` block at [custodian_agent.c:747-762](../roles/custodian/custodian_agent.c#L747-L762) with a fixed 64 KB window:

```c
char buf[65536];
size_t n;
http_send_headers(cfd, 200, "application/octet-stream", fsz);
while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
    if (socket_write_all(cfd, buf, n) < 0) break;
}
```

**Why:** today the Custodian allocates N MB per concurrent full-object read; a handful of Workers pulling a 30 MB object concurrently can exhaust process memory. This is a bugfix, not a feature. No client change.

**Related:** `http_send_binary` needs a streaming variant or a replacement; see [custodian_agent.c:741](../roles/custodian/custodian_agent.c#L741).

---

### 3.5 Manifest-aware range GET + info endpoint

**Range GET on a manifest:**

```
GET /objects/<manifest_hash>?offset=N&count=M
```

Today this returns a slice of the manifest JSON (wrong). Target:

1. Detect manifest with the existing `is_manifest_hash` probe ([custodian_agent.c:416-422](../roles/custodian/custodian_agent.c#L416-L422)).
2. Walk the shard list, locate the shard(s) containing floats `[N, N+M)`.
3. Allocate one bounded buffer sized to `M * sizeof(float)`, read the relevant slice from each shard, concatenate, send.

**Decision:** buffer the joined slice server-side. Request size is already bounded by `count`, and the code is half the size of streaming-across-`.obj`-files. A Worker asking for 100M floats in one call is a Worker bug.

**Info endpoint:**

```
GET /objects/<hash>/info
  → {"hash":"...","dtype":"f32","shape":[rows,features],
     "total_floats":N,"is_manifest":true,"shard_count":K,
     "status":"approved"}
```

Lets Workers plan fetches without pulling bytes. Falls out of the storage API (`storage_content_len`, shape already stored per §3.1).

---

## 4. Endpoint Summary After This Plan

| Endpoint | Method | Status |
|---|---|---|
| `/ingest` | POST | Extended: add `dtype`, use `features` for shape |
| `/ingest/begin` | POST | **New** |
| `/ingest/chunk` | POST | **New** |
| `/ingest/commit` | POST | **New** |
| `/ingest/manifest` | POST | **New** |
| `/objects/<hash>` | GET | Streamed (bugfix) |
| `/objects/<hash>?offset=&count=` | GET | Manifest-aware (bugfix + feature) |
| `/objects/<hash>/info` | GET | **New** |
| `/objects/<hash>` | DELETE | Unchanged |
| `/pool`, `/approve`, `/health`, `/peers` | — | Unchanged |

---

## 5. Order of Work

All items implemented 2026-04-23 in the order below.

1. **§3.4 streamed GET** ✓ — pure bugfix, zero client impact, unblocks concurrent large reads.
2. **§3.1 dtype + 2-D shape** ✓ — small, enables everything downstream to carry real geometry.
3. **§3.5 info endpoint + manifest-aware range** ✓ — Workers can now plan and fetch slices of real datasets.
4. **§3.2 chunked ingest** ✓ — biggest patch; uses §3.1's dtype/shape plumbing.
5. **§3.3 compose-from-hashes** ✓ — smallest patch, orthogonal.

---

## 6. Out of Scope

- HTTP `Range:` header support — nice-to-have, not needed while all consumers are in-house.
- Raising the 4 MiB body cap — chunked ingest replaces the need.
- Authentication on `/ingest*` — separate concern, tracked in `ROLE_CUSTODIAN.md` §Gaps.
- Partial-dataset approval semantics — rejected; Sentient approves whole manifests only.
- Manifest-of-manifests composition — flatten-one-level is enough for the current use cases.

---

## 7. Resolved Decisions

- **Chunk wire format** — raw bytes in body, metadata in query params. `POST /ingest/chunk?session=<id>&seq=<n>` with `Content-Type: application/octet-stream` and the raw dtype-sized payload. Dtype is locked at `begin()`, not re-sent per chunk. Server validates `content_length % dtype_size == 0`. No per-chunk CRC — TCP handles integrity on LAN.
- **Session cleanup on restart** — discard. In-memory sessions only; restart invalidates in-flight uploads, caller restarts from `begin()`. Rationale: persistence would require a disk session registry and recovery walk, for a rare failure window.
- **Info endpoint on pending objects** — serve. `/info` returns only metadata (dtype, shape, size, status); no content leak. Existence is already observable today via 403 vs 404 on `/objects/<hash>`. Lets Workers poll for approval flip without scanning `/pool`.

---

## 8. Addendum (Proposed): Read-Thread-Pool Concurrency

**Status:** Proposed (not implemented)
**Added:** 2026-04-23 after §1–§7 landed and end-to-end testing surfaced the single-thread bottleneck as the next pain point.

### 8.1 Problem

`handle_http` runs serially in one thread shared with the MQTT event loop. While a request is in flight — most painfully a multi-MB `GET /objects/<hash>` stream or a 4 MiB `POST /ingest/chunk` — every other client queues, and MQTT notifications (including Sentient approval callbacks) wait too. The 10 s recv/send timeout caps any single stall but does not fix the throughput ceiling: N Workers pulling M-byte datasets over a slow link total `N × M / bandwidth` wall-clock, not `max(N × M / bandwidth, M / bandwidth)`.

Measured operations by pain:
- **Dominant**: full `GET /objects/<hash>`, range `GET` on manifest (reads scale with dataset size and can stream for seconds)
- **Secondary**: `POST /ingest/chunk` (up to 4 MiB body; bounded but non-trivial)
- **Negligible**: `/info`, `/health`, `/pool`, `/approve`, `/ingest/begin`/`commit` (sub-millisecond)

### 8.2 Proposed Model

A small thread pool handles read-side work; everything else stays on the main thread. Asymmetric by design — reads scale with Worker fleet size, writes do not.

```
main thread         accept → recv → parse → dispatch
                                              ↓
              ┌─ light ops ─────────────────────┐
              │  /info /health /pool /approve   │ executes inline on main
              │  /ingest, /ingest/begin, /chunk │
              │  /ingest/commit, /ingest/manifest
              └──────────────────────────────────┘
                                              ↓
              ┌─ heavy reads ───────────────────┐
              │  GET /objects/<hash>            │ handed off to pool
              │  GET /objects/<hash>?offset=... │
              └──────────────────────────────────┘
                                              ↓
    read pool    worker × 4    ── bounded queue × 32
                 each: fopen, fread, send, fclose, served_count++
```

### 8.3 Handoff Contract

Main thread validates everything requiring shared state (approval gate, hash exists, `/info` branch) *before* handing off. Worker owns the `cfd` from push through close.

```c
typedef struct {
    compat_socket_t cfd;
    char     clean_hash[17];
    int      range_offset;      /* -1 if full-object GET */
    int      range_count;
} ReadJob;
```

Queue full → main thread responds `503 {"error":"read queue full"}` itself and moves on. Rationale: degrading to inline execution defeats the purpose of the pool; a fast 503 lets the client back off.

### 8.4 Shared State & Locking

Exactly one mutex is needed: **`g_items_lock` around the DataItem registry**. Acquired by:
- **Readers** (worker threads): `item_find` lookup, `served_count++`, `meta_write(it)` at the end of each served read
- **Writers** (main thread): `item_add`, status updates on approval, stale-check sweep mutations

Everything else stays main-thread-owned:
- `g_sessions[]` — not touched by reads
- `g_chain` — main only (ingest/commit appends)
- MQTT publish queue — main only
- NebulaDisk storage — files are opened per-request, independent handles; reads from different workers on different hashes never share a `FILE *`. Same-hash concurrent reads are safe (separate `fopen`, separate file position). `storage_put` uses atomic rename so mid-write partial visibility is not a concern for readers.

One latent hazard to fix while we're here:
- `static char shard_hashes[MANIFEST_MAX_SHARDS][17]` in the manifest range-GET path. Currently safe because single-threaded; must become a local stack/heap allocation (17 KB fits fine on any default thread stack). Same pattern in `/ingest/manifest` — already local there; range-GET needs to follow suit.

### 8.5 Primitives

Already available project-wide via MQTT-C's PAL:
- `pthread_t` / `pthread_create` / `pthread_join`
- `pthread_mutex_t` / `pthread_mutex_lock` / `_unlock`
- `pthread_cond_t` / `pthread_cond_wait` / `_signal`

On MinGW these resolve to winpthreads; on POSIX to native pthreads. No new dependency.

### 8.6 Scope

**In:**
- `ReadJob` queue + bounded ring buffer + mutex + condvar
- `N` worker threads (default 4, configurable via `--read-threads`)
- `g_items_lock` mutex, acquired around every `g_items[]` read/write site
- Move `static char shard_hashes[...]` to local allocation in the range-GET handler
- Graceful shutdown: signal condvar, join all workers, then close the listening socket
- 503 response for full queue

**Out:**
- Locking the ingest path for concurrent writes (ingest stays serialized on main; writers don't need a pool)
- Async/event-loop rewrite (recv/send stay blocking)
- Per-hash rate limiting / fairness (all reads are FIFO)
- Splitting MQTT onto its own thread — MQTT stays co-resident with main's event loop

### 8.7 Risks

- **Increased lock contention** if a writer holds `g_items_lock` across a large operation (e.g., stale-check scan). Keep critical sections small; move any slow work (`meta_write` disk I/O) outside the lock by copying fields into a local struct first.
- **`meta_write` from multiple threads** opens and writes to the same sidecar file. Two readers bumping `served_count` concurrently could interleave. Fix: take `g_items_lock` across the copy + `meta_write` call.
- **MQTT starvation** — if main is busy dispatching, MQTT events still wait. The pool only helps heavy reads; fast main work keeps MQTT responsive, which is still true after this change.
- **Windows thread stack size** — winpthreads defaults to 1 MB/thread × 4 threads = 4 MB extra BSS/stack. Acceptable.

### 8.8 Resolved Decisions

- **Worker count default** — `4`, configurable via `--read-threads N`. `N=0` disables the pool and reverts to inline serving (embedded/debug escape hatch). The old single-threaded path stays code-reachable as a quick production fallback.
- **Queue depth** — derived from worker count as `2 × N` (default 8). No separate flag. 32 was over-provisioned: at the 10 s per-request cap, 32 queued jobs is 80 s worst-case drain, beyond which the client at the back times out before being served — pure pain, no benefit. A small queue smooths normal bursts; saturation should fail fast with 503.
- **Served-count persistence** — deferred. Readers bump `served_count` in memory and mark the item dirty under `g_items_lock`; the existing staleness sweep (every 60 s, main thread) snapshots dirty items under the lock, releases, then `meta_write`s without holding the lock. Loses at most 60 s of increments on crash. Rationale: `served_count` is stats, not correctness; a per-read `fwrite` would be the dominant hot-path cost under concurrent load.
- **Queue-full response** — `503 {"error":"read queue full"}`, sent by the main thread. Inline fallback was rejected: it would mask saturation and defeat the pool's purpose.
- **Writer-side persistence** — unchanged. Approval flips and ingest-side `meta_write` calls remain synchronous on the main thread. Only reader-side `served_count` updates defer. Main never contends with itself, so those writes are already fast enough.
