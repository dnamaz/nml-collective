# Custodian — Data Engineer

## Role

The Custodian is the collective's data engineer. It sits between the outside world and the rest of the mesh: raw data (JSON arrays, CSV, or raw-byte streams) is posted to its ingestion endpoints, transformed into typed NebulaDisk tensors (`float32`, `float64`, or `uint8`), and submitted to the Sentient for quarantine approval. Once approved, the Custodian serves the binary objects directly to Workers over HTTP.

The Custodian does not execute NML programs, sign anything, or vote on consensus. Its job is to produce clean, addressable, approved tensor objects and keep them available to the rest of the mesh.

It was added to the original seven roles to relieve the Sentient of raw-data handling. The Sentient still owns approval authority; the Custodian owns **transformation, storage, and serving**.

## Identity

| Property | Value |
|----------|-------|
| Flag | `--role custodian` |
| Default HTTP port | `9004` |
| Executes programs | No |
| Signs programs | No |
| Votes on data | No (submits to Sentient) |
| Owns storage | Yes — local NebulaDisk object store |

## Responsibilities

### 1. Ingestion and Transformation

The Custodian accepts data via three paths, all writing into the same NebulaDisk object store:

**1a. Text ingest** — `POST /ingest` with a JSON body carrying `{name, format, dtype, features, data}`:

1. Parses `data` as JSON numeric array or CSV rows (`format` selects the parser)
2. Converts the parsed values into the declared `dtype` (`f32`, `f64`, or `u8`; validates u8 range)
3. If `features > 1`, records shape `[rows, features]` in the object header (else 1-D)
4. If element count ≤ `SHARD_FLOAT_COUNT` (8192), stores as a single NebulaDisk object
5. Otherwise splits into shards and builds a **manifest** JSON listing the shard hashes

Text ingest is capped at a 4 MiB request body; f64 values carry float32-limited precision because parsing goes through `strtof`. For larger datasets or full-precision f64, use chunked ingest.

**1b. Chunked ingest** — a three-endpoint state machine:

- `POST /ingest/begin` → allocates a session (up to `MAX_INGEST_SESSIONS` = 16 concurrent), returns a 16-hex session id and shard size
- `POST /ingest/chunk?session=&seq=` → appends raw dtype-sized bytes; length must be a multiple of `elem_size`; `seq` must match the session's `next_seq` (strict ordering)
- `POST /ingest/commit?session=` → flushes the trailing partial shard, builds a manifest, submits it to the Sentient

Sessions live only in memory; a Custodian restart abandons in-flight uploads. Sessions time out after `INGEST_SESSION_TTL_S` (600 s). Mid-chunk failures invalidate the session so retries cannot double-ingest.

**1c. Compose from hashes** — `POST /ingest/manifest` with `{name, shards:[...], features}`. Builds a new manifest referencing existing leaf objects (no raw data); all referenced hashes must exist, share a dtype, and share a uniform shard size (last may be smaller). Submitted to the Sentient as its own approvable unit.

Manifests carry up to `MANIFEST_MAX_SHARDS` (1024) shards, so a single dataset can hold up to ~8M elements.

### 2. Quarantine Submission

After storing the object (or manifest), the Custodian calls `POST /data/submit` on the Sentient with the hash, name, sample count, and author. The Sentient runs its quarantine logic. Shards themselves are never submitted — they are internal storage artifacts with `STATUS_SHARD`, promoted to `STATUS_APPROVED` only when their parent manifest is approved.

### 3. Approval Tracking

The Custodian subscribes to two MQTT topics published by the Sentient:

- `nml/data/approve` — flips the item (and, if a manifest, every listed shard) to `STATUS_APPROVED` and publishes `nml/data/ready` so Workers know the object is available
- `nml/data/reject` — flips the item (and its shards) to `STATUS_REJECTED`; the object stays on disk but is no longer served

### 4. Serving to Workers

Workers fetch data over HTTP from the Custodian:

- `GET /objects/<hash>` — full NebulaDisk `.obj` file (binary). Streamed in 64 KB windows off disk, so per-request memory is bounded regardless of object size.
- `GET /objects/<hash>?offset=N&count=M` — typed slice of the content payload. `offset`/`count` are in **elements of the stored dtype** (floats for f32, doubles for f64, bytes for u8). If `<hash>` is a manifest, the Custodian transparently joins across the shards covering `[offset, offset+count)` and returns one concatenated buffer.
- `GET /objects/<hash>/info` — metadata-only JSON: `hash`, `is_manifest`, `dtype`, `shape`, `total_elements`, `content_bytes`/`shard_count`, `status`. Available for every object regardless of approval status (no content leak); Workers poll it to pivot from `pending` to `approved` without scanning `/pool`.

Only approved objects are served on the data endpoints; pending/rejected/shard hashes return `403`. `/info` serves unconditionally. Each successful data read increments a `served_count` persisted alongside the object.

### 5. Staleness Monitoring

Every `STALE_POLL_S` (60 s), the Custodian scans approved items and publishes `nml/data/stale` for anything older than `--stale-after` (default 3600 s). A per-item cooldown prevents re-alerting more than once per stale interval.

### 6. Persistence and Recovery

Each object has a sidecar `.meta` file (`objects/<aa>/<hash>.meta`) storing fields that aren't in the NebulaDisk binary: name, author, status, timestamps, served_count. On startup the Custodian walks the objects directory and rebuilds its in-memory registry from these sidecars (Unix only; Windows starts empty).

## Endpoints

| Endpoint | Method | Purpose |
|----------|--------|---------|
| `/ingest` | POST | Accept JSON/CSV data with optional `dtype`+`features`, transform, submit to Sentient |
| `/ingest/begin` | POST | Open a chunked-ingest session, return id + shard size |
| `/ingest/chunk` | POST | Append raw dtype-sized bytes (query: `session`, `seq`) |
| `/ingest/commit` | POST | Flush trailing shard, build manifest, submit to Sentient (query: `session`) |
| `/ingest/manifest` | POST | Compose a new manifest from existing leaf hashes |
| `/objects/<hash>` | GET | Serve full NebulaDisk object (streamed, approved only) |
| `/objects/<hash>?offset=&count=` | GET | Typed slice; manifest-aware (joins across shards) |
| `/objects/<hash>/info` | GET | Metadata (dtype, shape, status); serves pending objects too |
| `/objects/<hash>` | DELETE | Remove object and cascade-delete manifest shards |
| `/pool` | GET | List all tracked items (excludes internal shards) |
| `/approve` | POST | Manual approval (admin/testing) |
| `/health` | GET | Agent status and item counts |
| `/peers` | GET | Known mesh peers |

## Topic Responsibilities

| Topic | Direction | Purpose |
|-------|-----------|---------|
| `nml/data/ready` | Publish | Object approved and serveable at `port` |
| `nml/data/stale` | Publish | Object has passed its freshness threshold |
| `nml/data/approve` | Subscribe | Sentient approval notifications |
| `nml/data/reject` | Subscribe | Sentient rejection notifications |
| `nml/heartbeat/<name>` | Publish | Standard mesh heartbeat |

## Data Layout

```
<data-dir>/
└── objects/
    ├── a3/
    │   ├── a3f1...b9.obj       # NebulaDisk binary (full object or manifest)
    │   └── a3f1...b9.meta      # sidecar: name, author, status, served_count
    └── ...
```

- Objects are content-addressed by a 16-char hex hash
- The first two hex chars are used as a shard directory to keep any single folder small
- Manifests are regular NebulaDisk objects whose content begins with `{"type":"manifest"...` — the Custodian detects them with a short probe read

## Relationship with Sentient

The Sentient owns approval authority; the Custodian owns data handling. A submission flow looks like:

1. External client posts raw data to the Custodian's `/ingest`
2. Custodian stores the object (or shards + manifest) locally
3. Custodian calls `POST /data/submit` on the Sentient with the hash
4. Sentient decides (quarantine, consensus, its own checks) and publishes `nml/data/approve` or `nml/data/reject`
5. Custodian flips status, publishes `nml/data/ready`, and begins serving Workers

The Custodian never signs, never votes, never rewrites the Sentient's decision.

## Relationship with Workers

Workers receive only the hash and the Custodian's `host:port` (carried in `nml/data/ready`). They fetch the object over HTTP, load the typed slice into their local memory, and execute programs against it. The range-fetch mode (`?offset=&count=`) lets a Worker pull only the portion of a dataset it needs; for manifests the join happens server-side so the Worker doesn't have to walk shard boundaries.

## Starting a Custodian

```bash
./custodian_agent \
    --name custodian_us \
    --broker 127.0.0.1 --broker-port 1883 \
    --port 9004 \
    --data-dir ./.custodian-data \
    --sentient 127.0.0.1 --sentient-port 9001 \
    --stale-after 3600
```

## Implementation Notes (C99)

- Registry is a fixed-size array of 256 items; when full, the first rejected slot is evicted
- Max single-request body is 4 MiB (applies to `/ingest` body and each `/ingest/chunk` body); max dataset is `MANIFEST_MAX_SHARDS × SHARD_FLOAT_COUNT` elements (~8M)
- HTTP server is single-threaded with a 10 s client timeout so a slow client cannot stall the MQTT loop
- Manifest detection is done by probing the first 18 bytes of the stored object for `{"type":"manifest"`
- Shard storage bypasses quarantine by design — only the manifest is an approvable unit
- Chunked-ingest sessions are in-memory (up to 16 concurrent) with a 600 s idle TTL; a restart abandons in-flight uploads
- Full-object GET is streamed off disk in 64 KB windows so per-request memory stays bounded regardless of object size
- The range-GET path assumes a uniform-stride manifest (all shards same size, last may be smaller); `/ingest/manifest` enforces this constraint on composition

## Gaps / TODO

- [ ] Sentient submission is HTTP-only; other agents mostly use MQTT — consider aligning
- [ ] No authentication on `/ingest*` or `/approve`
- [ ] Registry restore is Unix-only (Windows restarts empty and relies on re-ingestion)
- [ ] `/approve` admin endpoint bypasses Sentient entirely — useful for testing, risky in production
- [ ] Text `/ingest` with `dtype:"f64"` carries float32-limited precision (parser uses `strtof`); raw-byte chunked ingest is the full-precision path
- [ ] Non-uniform shard sizes in `/ingest/manifest` are rejected; lifting this needs a `shard_sizes[]` field and a range-GET rewrite
