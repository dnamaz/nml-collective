/*
 * custodian_agent.c — NML Collective Custodian role.
 *
 * Data engineer: accepts raw data via HTTP, transforms it into NebulaDisk
 * float32 tensors, submits them to Sentient for quarantine approval, promotes
 * approved objects into the local data pool, and serves stored objects to
 * Workers via GET /objects/<hash>.
 *
 * Usage:
 *   ./custodian_agent [--name NAME] [--broker HOST] [--broker-port PORT]
 *                     [--port HTTP_PORT] [--data-dir DIR]
 *                     [--sentient HOST] [--sentient-port PORT]
 *                     [--stale-after SECONDS]
 *
 * Inputs:  POST /ingest (raw JSON float array or CSV)
 *          nml/data/approve  (Sentient approval, plain JSON via MQTT)
 *          nml/data/reject   (Sentient rejection, plain JSON via MQTT)
 * Outputs: nml/data/ready    (notifies Workers that data is available)
 *          nml/data/stale    (staleness alerts)
 *          GET /objects/<hash>  (data serving)
 */

#define _POSIX_C_SOURCE 200809L

#include "../../edge/config.h"
#include "../../edge/msg.h"
#include "../../edge/identity.h"
#include "../../edge/peer_table.h"
#include "../../edge/mqtt_transport.h"
#include "../../edge/storage.h"
#include "../../edge/chain.h"
#include "../../edge/http_util.h"

/* Embedded landing page, generated from ui.html via `xxd -i`. */
#include "ui.html.h"

/* Preserve existing call-site names; shared helpers live in http_util. */
#define http_send  http_send_json
#define json_str   http_json_str

/* Direct MQTT publish for plain JSON topics */
#include "../../edge/mqtt/mqtt.h"

#include "compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <stdint.h>
#include <pthread.h>    /* winpthreads on MinGW, native pthreads on POSIX —
                         * already linked via MQTT-C's PAL */
#ifndef COMPAT_WINDOWS
#include <dirent.h>
#endif

/* ── Constants ───────────────────────────────────────────────────────── */

#define MAX_DATA_ITEMS        256
#define SHARD_FLOAT_COUNT     8192   /* floats per shard */
#define MANIFEST_MAX_SHARDS   1024   /* max shards per manifest (= 8M floats) */
#define HTTP_BUF_SZ           (256 * 1024)  /* large enough for max float payload */
#define HTTP_MAX_BODY_SZ      (4 * 1024 * 1024)
#define HEARTBEAT_INTERVAL_S 5
#define STALE_DEFAULT_S      3600    /* 1 hour default staleness threshold */
#define STALE_POLL_S         60      /* check for stale items every minute */
#define STALE_PEER_S         30

#define MAX_INGEST_SESSIONS     16
#define INGEST_SESSION_TTL_S    600  /* abandon chunked-ingest sessions after 10m */

#define READ_POOL_DEFAULT       4    /* worker threads for heavy GETs */
#define READ_POOL_MAX           32   /* hard cap on --read-threads */
#define READ_QUEUE_PER_WORKER   2    /* queue_depth = READ_QUEUE_PER_WORKER * N */

/* Data item status.  Note: Windows <winnt.h> defines ITEM_PENDING, so we
 * use an ITEM_* prefix to avoid the collision. */
#define ITEM_PENDING   0
#define ITEM_APPROVED  1
#define ITEM_REJECTED  2
#define ITEM_SHARD     3  /* internal shard — approved alongside its manifest */

/* ── Types ───────────────────────────────────────────────────────────── */

typedef struct {
    char   hash[17];          /* NebulaDisk content hash */
    char   name[64];          /* human-readable dataset name */
    char   author[64];        /* submitting agent/source */
    int    n_samples;         /* number of float32 values */
    int    status;            /* STATUS_* */
    time_t submitted_at;
    time_t approved_at;
    time_t last_stale_alert;  /* last time a stale alert was sent */
    int    served_count;      /* times this object has been requested */
    int    dirty;             /* served_count changed since last meta_write —
                               * flushed in bulk during the staleness sweep
                               * rather than per-read, to avoid disk I/O on
                               * the hot read path under concurrent load */
} DataItem;

/*
 * In-flight chunked-ingest session. Raw bytes arrive via /ingest/chunk and
 * are accumulated into shard_buf; when shard_buf fills (SHARD_FLOAT_COUNT
 * * elem_size bytes), its contents are stored as a shard and the hash
 * recorded in shard_hashes. /ingest/commit flushes any trailing partial
 * shard and builds the manifest.
 *
 * Sessions live only in memory — a Custodian restart abandons in-flight
 * uploads (see plans/CUSTODIAN_LARGE_DATA.md §7 decision).
 */
typedef struct {
    int    in_use;
    char   id[17];             /* 16 hex + NUL */
    char   name[64];
    char   author[64];
    int    dtype;              /* STORAGE_DTYPE_* */
    size_t elem_size;          /* bytes per element */
    int    features;

    /* Optional caller-supplied shape. When user_ndims > 0, commit stores this
     * shape in the manifest (and validates product(shape)*elem_size equals
     * total_bytes); otherwise commit derives a 1-D or 2-D shape from
     * `features` the same way /ingest does. */
    uint32_t user_shape[STORAGE_MAX_NDIMS];
    int      user_ndims;

    int    next_seq;           /* next expected seq number */

    char  *shard_buf;          /* SHARD_FLOAT_COUNT * elem_size bytes */
    int    shard_buf_bytes;
    int    shard_fill;         /* bytes currently in shard_buf */

    char   (*shard_hashes)[17];
    int    shard_cap;
    int    shard_count;
    int    total_bytes;        /* across completed shards + in-progress fill.
                                * total_elements is derived at use sites as
                                * total_bytes / elem_size — tracking bytes
                                * keeps the count exact when a recv returns
                                * a short unaligned slice and the partial
                                * element spills into the next iteration. */

    time_t started_at;
    time_t touched_at;
} IngestSession;

/* ── Globals ─────────────────────────────────────────────────────────── */

static volatile int g_running = 1;
static void on_signal(int sig) { (void)sig; g_running = 0; }

static char    g_machine_hash_hex[17];
static uint8_t g_machine_hash_bytes[8];
static char    g_node_id_hex[17];
static char    g_identity_payload[34];

static MQTTTransport g_mqtt;
static PeerTable     g_peers;
static Chain         g_chain;

static DataItem g_items[MAX_DATA_ITEMS];
static int      g_item_count = 0;
/* Protects g_items[] for access from main + read-pool worker threads.
 * Writers (ingest/approve/stale-sweep) and readers (served_count bumps) all
 * take this. Critical sections must not call blocking I/O (meta_write, MQTT
 * publish, storage_put) while holding it — copy fields out first. */
static pthread_mutex_t g_items_lock = PTHREAD_MUTEX_INITIALIZER;

static IngestSession g_sessions[MAX_INGEST_SESSIONS];
static uint64_t      g_session_counter = 0;

/* ── Read-thread pool (heavy GET /objects/<hash> serving) ─────────────
 * Main thread recv/parses/validates the request, then hands off cfd + the
 * parsed state as a ReadJob to a worker. Worker owns the cfd lifecycle
 * (close on return). Queue-full → main responds 503 itself and moves on. */
typedef struct {
    compat_socket_t cfd;
    char            clean_hash[17];
    int             range_offset;  /* -1 if full-object GET */
    int             range_count;
} ReadJob;

static int              g_read_pool_size   = READ_POOL_DEFAULT;
static pthread_t       *g_read_threads     = NULL;    /* size g_read_pool_size */
static ReadJob         *g_read_queue       = NULL;    /* ring, size g_read_queue_cap */
static int              g_read_queue_cap   = 0;
static int              g_rq_head          = 0;
static int              g_rq_tail          = 0;
static pthread_mutex_t  g_rq_lock          = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   g_rq_cond          = PTHREAD_COND_INITIALIZER;

static const char *g_agent_name    = "custodian";
static char g_broker_host[128]     = "127.0.0.1";
static uint16_t g_broker_port      = 1883;
static uint16_t g_http_port        = 9004;
static char g_data_dir[256]        = "./.custodian-data";
static char g_sentient_host[128]   = "127.0.0.1";
static uint16_t g_sentient_port    = 9001;
static time_t g_stale_after        = STALE_DEFAULT_S;

/* JSON string extraction lives in edge/http_util.c (see #define above). */

/* ── Data transformation ─────────────────────────────────────────────── */

/*
 * Map a dtype name from /ingest JSON ("f32"|"f64"|"u8") to STORAGE_DTYPE_*.
 * Returns -1 if the name is unknown.
 */
static int dtype_from_str(const char *s)
{
    if (!s || !*s)               return STORAGE_DTYPE_FLOAT32;  /* default */
    if (strcmp(s, "f32") == 0)   return STORAGE_DTYPE_FLOAT32;
    if (strcmp(s, "f64") == 0)   return STORAGE_DTYPE_FLOAT64;
    if (strcmp(s, "u8")  == 0)   return STORAGE_DTYPE_UINT8;
    return -1;
}

/*
 * Canonical string form of a dtype — used in manifest JSON and /ingest
 * response bodies. Returns "unknown" for unrecognized codes.
 */
static const char *dtype_to_str(int dtype)
{
    switch (dtype) {
        case STORAGE_DTYPE_FLOAT32: return "f32";
        case STORAGE_DTYPE_FLOAT64: return "f64";
        case STORAGE_DTYPE_UINT8:   return "u8";
        default:                    return "unknown";
    }
}

/* Byte size per element for the dtypes /ingest accepts. */
static size_t dtype_byte_size(int dtype)
{
    switch (dtype) {
        case STORAGE_DTYPE_UINT8:   return 1;
        case STORAGE_DTYPE_FLOAT32: return 4;
        case STORAGE_DTYPE_FLOAT64: return 8;
        default:                    return 0;
    }
}

/*
 * Convert a parsed float32 buffer into the caller's target dtype, allocating
 * a fresh buffer. For FLOAT32 the input buffer is reused in place (no copy)
 * and *out_owned is set to 0 so the caller does not free it.
 *
 * Returns 0 on success, -1 if a u8 value is out of [0, 255], -2 on OOM.
 *
 * Note: text /ingest parses values via strtof, so f64 output carries
 * float32-limited precision. Chunked ingest (§3.2) is the full-precision
 * path for f64.
 */
static int convert_floats_to_dtype(const float *src, int n, int dtype,
                                   void **out_buf, int *out_owned)
{
    if (dtype == STORAGE_DTYPE_FLOAT32) {
        *out_buf   = (void *)src;
        *out_owned = 0;
        return 0;
    }
    size_t elem = dtype_byte_size(dtype);
    if (elem == 0) return -1;

    void *buf = malloc((size_t)n * elem);
    if (!buf) return -2;

    if (dtype == STORAGE_DTYPE_FLOAT64) {
        double *dst = (double *)buf;
        for (int i = 0; i < n; i++) dst[i] = (double)src[i];
    } else if (dtype == STORAGE_DTYPE_UINT8) {
        uint8_t *dst = (uint8_t *)buf;
        for (int i = 0; i < n; i++) {
            if (src[i] < 0.0f || src[i] > 255.0f) { free(buf); return -1; }
            dst[i] = (uint8_t)src[i];
        }
    }
    *out_buf   = buf;
    *out_owned = 1;
    return 0;
}

/*
 * Parse a JSON array (or comma-separated values) of numbers into float32.
 * Handles both "[1.0, 2.0, 3.0]" and "1.0,2.0,3.0" formats.
 * Returns number of floats parsed, or -1 on error.
 */
static int parse_floats(const char *src, float *out, int max_count)
{
    if (!src || !out || max_count <= 0) return -1;

    const char *p = src;
    /* Skip leading whitespace and opening bracket */
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '[') p++;

    int count = 0;
    char *end;
    while (*p && *p != ']' && count < max_count) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
        if (*p == ']' || *p == '\0') break;
        if (*p == ',') { p++; continue; }
        float v = strtof(p, &end);
        if (end == p) break;   /* no conversion */
        out[count++] = v;
        p = end;
    }
    return count;
}

/*
 * Parse CSV rows: each row is a line, values are comma-separated floats.
 * All rows are flattened into a single float32 array.
 * Returns total floats parsed.
 */
static int parse_csv(const char *src, float *out, int max_count)
{
    if (!src || !out || max_count <= 0) return -1;
    int total = 0;
    const char *line = src;
    while (*line && total < max_count) {
        /* Find end of line */
        const char *eol = strchr(line, '\n');
        char row[1024];
        size_t row_len = eol ? (size_t)(eol - line) : strlen(line);
        if (row_len >= sizeof(row)) row_len = sizeof(row) - 1;
        memcpy(row, line, row_len);
        row[row_len] = '\0';

        /* Skip empty / comment lines */
        if (row[0] == '\0' || row[0] == '#') {
            line = eol ? eol + 1 : line + row_len;
            continue;
        }

        int n = parse_floats(row, out + total, max_count - total);
        if (n > 0) total += n;
        line = eol ? eol + 1 : line + row_len;
        if (!eol) break;
    }
    return total;
}

/* ── Internal HTTP client ────────────────────────────────────────────── */

static int http_post(const char *host, uint16_t port,
                     const char *path, const char *body,
                     char *resp_buf, size_t resp_sz)
{
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons(port);
    addr.sin_addr.s_addr = inet_addr(host);

    compat_socket_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == COMPAT_INVALID_SOCKET) return -1;
    struct timeval tv = {5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, COMPAT_SOCKOPT_CAST(&tv), sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, COMPAT_SOCKOPT_CAST(&tv), sizeof(tv));
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        compat_close_socket(fd); return -1;
    }

    char req[4096];
    int req_len = snprintf(req, sizeof(req),
        "POST %s HTTP/1.1\r\n"
        "Host: %s:%u\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n\r\n%s",
        path, host, port, strlen(body), body);
    send(fd, req, (size_t)req_len, 0);

    char raw[HTTP_BUF_SZ];
    int rn = recv(fd, raw, sizeof(raw) - 1, 0);
    compat_close_socket(fd);
    if (rn <= 0) return -1;
    raw[rn] = '\0';
    char *hdr_end = strstr(raw, "\r\n\r\n");
    if (!hdr_end) return -1;
    hdr_end += 4;
    size_t bl = (size_t)(rn - (hdr_end - raw));
    if (bl >= resp_sz) bl = resp_sz - 1;
    memcpy(resp_buf, hdr_end, bl);
    resp_buf[bl] = '\0';
    return (int)bl;
}

/* ── Data store directory init ───────────────────────────────────────── */

static void ensure_data_dir(void)
{
    compat_mkdir(g_data_dir, 0755);
    char obj_dir[280];
    snprintf(obj_dir, sizeof(obj_dir), "%s/objects", g_data_dir);
    compat_mkdir(obj_dir, 0755);
}

/* ── Sidecar .meta persistence ───────────────────────────────────────── */

/*
 * Write (or overwrite) {data_dir}/objects/{hash[0:2]}/{hash}.meta with the
 * fields that are not stored inside the NebulaDisk binary.
 */
static void meta_write(const DataItem *it)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/objects/%.2s/%s.meta",
             g_data_dir, it->hash, it->hash);
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f,
        "name=%s\nauthor=%s\nn_samples=%d\n"
        "status=%d\nsubmitted_at=%ld\napproved_at=%ld\n"
        "last_stale_alert=%ld\nserved_count=%d\n",
        it->name, it->author, it->n_samples,
        it->status, (long)it->submitted_at, (long)it->approved_at,
        (long)it->last_stale_alert, it->served_count);
    fclose(f);
}

/*
 * Read a .meta file for the given hash into *out.  The hash field is
 * pre-populated by the caller; all other fields are filled from the file.
 * Returns 0 on success, -1 if the file does not exist or cannot be parsed.
 */
static int meta_read(const char *hash, DataItem *out)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/objects/%.2s/%s.meta",
             g_data_dir, hash, hash);
    FILE *f = fopen(path, "r");
    if (!f) return -1;

    memset(out, 0, sizeof(*out));
    snprintf(out->hash, sizeof(out->hash), "%s", hash);

    char line[256];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        if (len > 0 && line[len - 1] == '\n') line[--len] = '\0';
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *key = line;
        const char *val = eq + 1;
        if (strcmp(key, "name") == 0)
            snprintf(out->name, sizeof(out->name), "%s", val);
        else if (strcmp(key, "author") == 0)
            snprintf(out->author, sizeof(out->author), "%s", val);
        else if (strcmp(key, "n_samples") == 0)
            out->n_samples = atoi(val);
        else if (strcmp(key, "status") == 0)
            out->status = atoi(val);
        else if (strcmp(key, "submitted_at") == 0)
            out->submitted_at = (time_t)atol(val);
        else if (strcmp(key, "approved_at") == 0)
            out->approved_at = (time_t)atol(val);
        else if (strcmp(key, "last_stale_alert") == 0)
            out->last_stale_alert = (time_t)atol(val);
        else if (strcmp(key, "served_count") == 0)
            out->served_count = atoi(val);
    }
    fclose(f);
    return 0;
}

/*
 * Add a DataItem that was read from disk on startup.  Unlike item_add(),
 * this preserves the existing status, timestamps, and served_count.
 * Returns a pointer to the placed item, or NULL if the registry is full.
 */
static DataItem *item_add_restored(const DataItem *src)
{
    if (g_item_count >= MAX_DATA_ITEMS) return NULL;
    DataItem *it = &g_items[g_item_count++];
    *it = *src;
    return it;
}

/*
 * Walk the objects directory and reconstruct g_items[] from .meta sidecar
 * files.  Only objects whose .obj file still exists on disk are restored.
 * No-op on Windows (registry starts empty; items are re-ingested over MQTT).
 */
static void scan_and_restore(void)
{
#ifndef COMPAT_WINDOWS
    char obj_dir[300];
    snprintf(obj_dir, sizeof(obj_dir), "%s/objects", g_data_dir);

    DIR *top = opendir(obj_dir);
    if (!top) return;

    struct dirent *sub_ent;
    while ((sub_ent = readdir(top)) != NULL) {
        if (sub_ent->d_name[0] == '.') continue;

        char sub_path[512];
        snprintf(sub_path, sizeof(sub_path), "%s/%s",
                 obj_dir, sub_ent->d_name);

        DIR *sub = opendir(sub_path);
        if (!sub) continue;

        struct dirent *file_ent;
        while ((file_ent = readdir(sub)) != NULL) {
            const char *fname = file_ent->d_name;
            size_t flen = strlen(fname);
            if (flen < 6 || strcmp(fname + flen - 5, ".meta") != 0) continue;

            char hash[17] = {0};
            size_t hlen = flen - 5;
            if (hlen > 16) hlen = 16;
            memcpy(hash, fname, hlen);

            if (!storage_exists(g_data_dir, hash)) continue;

            DataItem item;
            if (meta_read(hash, &item) != 0) continue;

            DataItem *it = item_add_restored(&item);
            if (it)
                printf("[custodian] restored  hash=%s  name=%s  status=%d\n",
                       hash, item.name, item.status);
        }
        closedir(sub);
    }
    closedir(top);
    printf("[custodian] restored %d item(s) from disk\n", g_item_count);
#else
    printf("[custodian] registry restore not supported on Windows; starting empty\n");
#endif
}

/* ── DataItem helpers ────────────────────────────────────────────────── */

static DataItem *item_find(const char *hash)
{
    for (int i = 0; i < g_item_count; i++) {
        if (strcmp(g_items[i].hash, hash) == 0)
            return &g_items[i];
    }
    return NULL;
}

static DataItem *item_add(const char *hash, const char *name,
                          const char *author, int n_samples)
{
    /* Takes g_items_lock for the slot-allocation + field-init work so a
     * read-pool worker iterating g_items in note_served() never sees a
     * partially-constructed entry. meta_write is the heavy part and runs
     * outside the lock — the slot is fully initialized by then and
     * read-only for everyone else. */
    pthread_mutex_lock(&g_items_lock);
    DataItem *it = NULL;
    if (g_item_count >= MAX_DATA_ITEMS) {
        /* Pool full: evict the first rejected slot to make room */
        for (int i = 0; i < g_item_count; i++) {
            if (g_items[i].status == ITEM_REJECTED) {
                it = &g_items[i];
                break;
            }
        }
        if (!it) {
            pthread_mutex_unlock(&g_items_lock);
            return NULL;
        }
    } else {
        it = &g_items[g_item_count++];
    }
    memset(it, 0, sizeof(*it));
    snprintf(it->hash, sizeof(it->hash), "%s", hash);
    snprintf(it->name, sizeof(it->name), "%s", name);
    snprintf(it->author, sizeof(it->author), "%s", author);
    it->n_samples    = n_samples;
    it->status       = ITEM_PENDING;
    it->submitted_at = time(NULL);
    pthread_mutex_unlock(&g_items_lock);

    meta_write(it);
    return it;
}

/* ── Manifest helpers ────────────────────────────────────────────────── */

/*
 * Check if a stored object's content begins with the manifest type marker.
 * Returns 1 if it is a manifest, 0 otherwise.
 */
static int is_manifest_hash(const char *hash)
{
    char probe[32];
    int n = storage_get(g_data_dir, hash, probe, sizeof(probe));
    if (n < 20) return 0;
    return strncmp(probe, "{\"type\":\"manifest\"", 18) == 0;
}

/*
 * Iterate over the "shards":[...] array in a manifest JSON string and call
 * cb(shard_hash, userdata) for each 16-char hex hash.
 */
typedef void (*shard_cb)(const char *shard_hash, void *ud);

static void manifest_each_shard(const char *manifest_json,
                                shard_cb cb, void *ud)
{
    const char *p = strstr(manifest_json, "\"shards\":[");
    if (!p) return;
    p += 10; /* skip past "[" */
    while (*p) {
        while (*p == ' ' || *p == ',') p++;
        if (*p == ']' || *p == '\0') break;
        if (*p == '"') {
            p++;
            char h[17] = {0};
            int i = 0;
            while (*p && *p != '"' && i < 16) h[i++] = *p++;
            if (*p == '"') p++;
            if (i == 16) cb(h, ud);
        } else {
            p++;
        }
    }
}

/*
 * Parse a "<key>":<int> field out of a JSON string via strstr + atoi.
 * Accepts both unquoted numbers ("k":7) and quoted ("k":"7") — the latter
 * for parity with http_json_str, which only handles quoted strings, so a
 * caller that accidentally quotes an integer still gets the right value.
 *
 * Returns the integer, or -1 if the key is absent. A literal value of -1 is
 * indistinguishable from absence — callers that care use a default instead
 * of treating -1 as a signal.
 */
static int json_int_field(const char *json, const char *key)
{
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\":", key);
    const char *p = strstr(json, needle);
    if (!p) return -1;
    p += strlen(needle);
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '"') p++;
    return atoi(p);
}

/*
 * Parse a "<key>":[N,N,N] JSON integer array into out[0..max-1].
 * Returns the number of dims parsed, 0 if the key is present but the array
 * is empty, or -1 if the key is absent / value is not an array / contains
 * a negative dim. The JSON parser is intentionally lax — no support for
 * nested arrays, bools, or non-integer dims.
 */
static int json_int_array(const char *json, const char *key,
                          uint32_t *out, int max)
{
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\":", key);
    const char *p = strstr(json, needle);
    if (!p) return -1;
    p += strlen(needle);
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '[') return -1;
    p++;
    int n = 0;
    while (*p && *p != ']') {
        while (*p == ' ' || *p == '\t' || *p == ',' || *p == '\n') p++;
        if (*p == ']' || !*p) break;
        if (n >= max) return -1;
        char *end;
        long v = strtol(p, &end, 10);
        if (end == p || v < 0) return -1;
        out[n++] = (uint32_t)v;
        p = end;
    }
    return n;
}

/* Render a shape array into a JSON-ish "[a,b,c]" string. Returns characters
 * written (excluding NUL); output is always NUL-terminated. */
static int shape_to_json(const uint32_t *shape, int ndims,
                         char *out, size_t out_sz)
{
    if (out_sz == 0) return 0;
    int sp = snprintf(out, out_sz, "[");
    for (int i = 0; i < ndims && (size_t)sp < out_sz; i++) {
        sp += snprintf(out + sp, out_sz - (size_t)sp,
                       "%s%u", i == 0 ? "" : ",", shape[i]);
    }
    if ((size_t)sp < out_sz)
        sp += snprintf(out + sp, out_sz - (size_t)sp, "]");
    return sp;
}

/* Collector callback for manifest_each_shard — appends shard hashes into
 * a caller-owned fixed-capacity array. */
typedef struct {
    char (*hashes)[17];
    int  cap;
    int  count;
} shard_collect_ctx;

static void shard_collect_cb(const char *shard_hash, void *ud)
{
    shard_collect_ctx *ctx = (shard_collect_ctx *)ud;
    if (ctx->count >= ctx->cap) return;
    memcpy(ctx->hashes[ctx->count], shard_hash, 16);
    ctx->hashes[ctx->count][16] = '\0';
    ctx->count++;
}

static const char *item_status_str(int status)
{
    switch (status) {
        case ITEM_PENDING:  return "pending";
        case ITEM_APPROVED: return "approved";
        case ITEM_REJECTED: return "rejected";
        case ITEM_SHARD:    return "shard";
        default:            return "unknown";
    }
}

static void approve_shard_cb(const char *shard_hash, void *ud)
{
    (void)ud;
    DataItem *s = item_find(shard_hash);
    if (!s) return;
    if (s->status == ITEM_SHARD || s->status == ITEM_PENDING) {
        s->status      = ITEM_APPROVED;
        s->approved_at = time(NULL);
        meta_write(s);
    }
}

static void reject_shard_cb(const char *shard_hash, void *ud)
{
    (void)ud;
    DataItem *s = item_find(shard_hash);
    if (s) { s->status = ITEM_REJECTED; meta_write(s); }
}

/* ── Chunked-ingest session pool ─────────────────────────────────────── */

/*
 * Generate a 16-hex session id from (time, process counter, address).
 * Strong enough for in-process uniqueness; not a security token.
 */
static void session_generate_id(char out[17])
{
    g_session_counter++;
    uint64_t t   = (uint64_t)time(NULL);
    uint64_t mix = (t * 0xFEEDFACECAFEBEEFULL)
                 ^ (g_session_counter * 0x9E3779B97F4A7C15ULL)
                 ^ ((uint64_t)(uintptr_t)&g_session_counter);
    snprintf(out, 17, "%016llx", (unsigned long long)mix);
}

static IngestSession *session_find(const char *id)
{
    if (!id || !*id) return NULL;
    for (int i = 0; i < MAX_INGEST_SESSIONS; i++) {
        if (g_sessions[i].in_use && strcmp(g_sessions[i].id, id) == 0)
            return &g_sessions[i];
    }
    return NULL;
}

static IngestSession *session_alloc(void)
{
    for (int i = 0; i < MAX_INGEST_SESSIONS; i++) {
        if (!g_sessions[i].in_use) return &g_sessions[i];
    }
    return NULL;
}

static void session_free(IngestSession *s)
{
    if (!s) return;
    free(s->shard_buf);
    free(s->shard_hashes);
    memset(s, 0, sizeof(*s));
}

/* Flush the in-progress shard to storage and record its hash. Returns 0 on
 * success, -1 on storage failure or capacity overflow. */
static int session_flush_shard(IngestSession *s)
{
    if (s->shard_fill == 0) return 0;
    if (s->shard_count >= s->shard_cap) return -1;

    int shard_len = s->shard_fill / (int)s->elem_size;
    char shard_name[128];
    snprintf(shard_name, sizeof(shard_name),
             "%s_shard_%d", s->name, s->shard_count);

    char shash[17];
    uint32_t shard_shape[1] = { (uint32_t)shard_len };
    if (storage_put_shaped(g_data_dir, s->shard_buf,
                           (size_t)s->shard_fill,
                           STORAGE_OBJ_DATA, s->dtype,
                           1, shard_shape,
                           s->author, shard_name,
                           shash) < 0) {
        return -1;
    }
    memcpy(s->shard_hashes[s->shard_count], shash, 16);
    s->shard_hashes[s->shard_count][16] = '\0';

    /* Track shard as ITEM_SHARD so approval of the eventual manifest can
     * flip it to APPROVED alongside. */
    DataItem *sit = item_find(shash);
    if (!sit) {
        sit = item_add(shash, shard_name, s->author, shard_len);
        if (sit) { sit->status = ITEM_SHARD; meta_write(sit); }
    }

    s->shard_count++;
    s->shard_fill = 0;
    return 0;
}

/*
 * Append bytes from a chunk into the session. Spills full shards to storage
 * as the buffer fills. Returns 0 on success, -1 on storage/capacity failure.
 * The whole chunk (across calls) must total a multiple of s->elem_size;
 * a single call may carry a sub-element slice — tracked as bytes here so
 * partial elements spill cleanly into the next iteration.
 */
static int session_ingest_bytes(IngestSession *s,
                                const char *data, size_t len)
{
    while (len > 0) {
        int room = s->shard_buf_bytes - s->shard_fill;
        size_t take = (len < (size_t)room) ? len : (size_t)room;
        memcpy(s->shard_buf + s->shard_fill, data, take);
        s->shard_fill   += (int)take;
        s->total_bytes  += (int)take;
        data += take;
        len  -= take;

        if (s->shard_fill == s->shard_buf_bytes) {
            if (session_flush_shard(s) < 0) return -1;
        }
    }
    return 0;
}

/* Drop sessions older than INGEST_SESSION_TTL_S. Called from the main loop. */
static void session_sweep(time_t now)
{
    for (int i = 0; i < MAX_INGEST_SESSIONS; i++) {
        if (!g_sessions[i].in_use) continue;
        if (now - g_sessions[i].touched_at >= INGEST_SESSION_TTL_S) {
            printf("[custodian] ingest session %s timed out after %lds\n",
                   g_sessions[i].id,
                   (long)(now - g_sessions[i].touched_at));
            session_free(&g_sessions[i]);
        }
    }
}

/* ── Approval + ready notification ──────────────────────────────────── */

static void on_approved(const char *hash)
{
    DataItem *it = item_find(hash);
    if (!it) return;
    if (it->status == ITEM_APPROVED) return;

    it->status      = ITEM_APPROVED;
    it->approved_at = time(NULL);

    /* If this is a manifest, promote all its shards too */
    if (is_manifest_hash(hash)) {
        char mj[MANIFEST_MAX_SHARDS * 20 + 512];
        int n = storage_get(g_data_dir, hash, mj, sizeof(mj));
        if (n > 0) manifest_each_shard(mj, approve_shard_cb, NULL);
    }

    /* Record approval in the transaction chain */
    char chain_payload[64];
    int cp_len = snprintf(chain_payload, sizeof(chain_payload),
                          "{\"hash\":\"%s\"}", hash);
    chain_append(&g_chain, CHAIN_TX_DATA_APPROVE, chain_payload, (size_t)cp_len);

    /* Publish nml/data/ready so Workers know this object is available */
    char json[256];
    int n = snprintf(json, sizeof(json),
        "{\"hash\":\"%s\",\"name\":\"%s\","
         "\"n_samples\":%d,\"port\":%u}",
        it->hash, it->name, it->n_samples, g_http_port);
    mqtt_publish(&g_mqtt.client, "nml/data/ready",
                 (const uint8_t *)json, (size_t)n,
                 MQTT_PUBLISH_QOS_1);
    mqtt_sync(&g_mqtt.client);
    meta_write(it);
    printf("[custodian] data ready  hash=%s  name=%s  samples=%d\n",
           it->hash, it->name, it->n_samples);
}

static void on_rejected(const char *hash)
{
    DataItem *it = item_find(hash);
    if (!it) return;
    it->status = ITEM_REJECTED;
    meta_write(it);

    /* If this is a manifest, also reject all its shards */
    if (is_manifest_hash(hash)) {
        char mj[MANIFEST_MAX_SHARDS * 20 + 512];
        int n = storage_get(g_data_dir, hash, mj, sizeof(mj));
        if (n > 0) manifest_each_shard(mj, reject_shard_cb, NULL);
    }

    /* Record rejection in the transaction chain */
    char chain_payload[64];
    int cp_len = snprintf(chain_payload, sizeof(chain_payload),
                          "{\"hash\":\"%s\"}", hash);
    chain_append(&g_chain, CHAIN_TX_DATA_REJECT, chain_payload, (size_t)cp_len);
}

/* ── Staleness monitoring ────────────────────────────────────────────── */

static void check_staleness(void)
{
    time_t now = time(NULL);
    for (int i = 0; i < g_item_count; i++) {
        DataItem *it = &g_items[i];
        if (it->status != ITEM_APPROVED) continue;
        time_t age = now - it->approved_at;
        if (age < g_stale_after) continue;
        /* Cooldown: don't re-alert until another full stale_after interval */
        if (it->last_stale_alert > 0 &&
            (now - it->last_stale_alert) < g_stale_after) continue;

        char json[256];
        int n = snprintf(json, sizeof(json),
            "{\"hash\":\"%s\",\"name\":\"%s\","
             "\"age_seconds\":%ld}",
            it->hash, it->name, (long)age);
        mqtt_publish(&g_mqtt.client, "nml/data/stale",
                     (const uint8_t *)json, (size_t)n,
                     MQTT_PUBLISH_QOS_1);
        mqtt_sync(&g_mqtt.client);
        printf("[custodian] stale data  hash=%s  age=%lds\n",
               it->hash, (long)age);

        it->last_stale_alert = now;
    }
}

/* ── Ledger handlers live in edge/ledger_http.c (shared module) ───────── */

#include "../../edge/ledger_http.h"

/* ── HTTP server ─────────────────────────────────────────────────────── */

static compat_socket_t g_http_fd = COMPAT_INVALID_SOCKET;

/* http_listen / http_send / http_send_html / http_send_binary /
 * http_recv_full all live in edge/http_util.c — shared across roles. */

/* ── Read-pool helpers ───────────────────────────────────────────────── */

/*
 * Worker-side served_count bump. Holds g_items_lock briefly; the actual
 * disk write happens later in flush_dirty_items() on the main thread.
 */
static void note_served(const char *hash)
{
    pthread_mutex_lock(&g_items_lock);
    for (int i = 0; i < g_item_count; i++) {
        if (strcmp(g_items[i].hash, hash) == 0) {
            g_items[i].served_count++;
            g_items[i].dirty = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_items_lock);
}

/*
 * Snapshot dirty items under the lock, release, then meta_write each copy
 * without holding the lock so disk I/O can never block readers. Called
 * from the main thread during the staleness sweep (~60 s cadence).
 */
static void flush_dirty_items(void)
{
    DataItem snapshot[MAX_DATA_ITEMS];
    int n = 0;
    pthread_mutex_lock(&g_items_lock);
    for (int i = 0; i < g_item_count; i++) {
        if (g_items[i].dirty) {
            snapshot[n++] = g_items[i];
            g_items[i].dirty = 0;
        }
    }
    pthread_mutex_unlock(&g_items_lock);
    for (int i = 0; i < n; i++) meta_write(&snapshot[i]);
}

static int read_queue_push(compat_socket_t cfd, const char *hash,
                           int off, int cnt)
{
    pthread_mutex_lock(&g_rq_lock);
    int next = (g_rq_tail + 1) % g_read_queue_cap;
    if (next == g_rq_head) {
        pthread_mutex_unlock(&g_rq_lock);
        return -1;
    }
    g_read_queue[g_rq_tail].cfd = cfd;
    memcpy(g_read_queue[g_rq_tail].clean_hash, hash, 17);
    g_read_queue[g_rq_tail].range_offset = off;
    g_read_queue[g_rq_tail].range_count  = cnt;
    g_rq_tail = next;
    pthread_cond_signal(&g_rq_cond);
    pthread_mutex_unlock(&g_rq_lock);
    return 0;
}

/*
 * Serve a GET /objects/<hash> read. Called either inline on main (pool
 * disabled) or from a pool worker. Closes cfd before returning. Approval
 * and hash-existence were validated by the caller; this function focuses
 * on the byte-serving paths. All local state only — no pointers into
 * g_items, and the only shared-state touch is note_served() at the end.
 */
static void serve_read_job(const ReadJob *job)
{
    compat_socket_t cfd   = job->cfd;
    const char     *hash  = job->clean_hash;
    int             r_off = job->range_offset;
    int             r_cnt = job->range_count;

    char obj_path_buf[512];
    if (storage_path(g_data_dir, hash,
                     obj_path_buf, sizeof(obj_path_buf)) < 0) {
        http_send(cfd, 500, "{\"error\":\"storage error\"}");
        compat_close_socket(cfd); return;
    }

    if (r_off >= 0 && r_cnt > 0) {
        /* Range serving. Units are elements of the stored dtype — floats
         * for f32, doubles for f64, bytes for u8. For manifests, join
         * across the shards covering [offset, offset+count) server-side. */
        int is_mani = is_manifest_hash(hash);

        if (is_mani) {
            char mj[MANIFEST_MAX_SHARDS * 20 + 512];
            int mjn = storage_get(g_data_dir, hash, mj, sizeof(mj));
            if (mjn <= 0) {
                http_send(cfd, 500,
                    "{\"error\":\"manifest read failed\"}");
                compat_close_socket(cfd); return;
            }

            char mdtype[16] = "f32";
            http_json_str(mj, "dtype", mdtype, sizeof(mdtype));
            int dt = dtype_from_str(mdtype);
            if (dt < 0) dt = STORAGE_DTYPE_FLOAT32;
            size_t elem = dtype_byte_size(dt);
            if (elem == 0) elem = sizeof(float);

            int total = json_int_field(mj, "total_floats");
            int ssize = json_int_field(mj, "shard_float_count");
            if (total <= 0 || ssize <= 0) {
                http_send(cfd, 500,
                    "{\"error\":\"manifest malformed\"}");
                compat_close_socket(cfd); return;
            }
            if (r_off >= total) {
                http_send(cfd, 416,
                    "{\"error\":\"range not satisfiable\"}");
                compat_close_socket(cfd); return;
            }
            if (r_off + r_cnt > total) r_cnt = total - r_off;

            /* Per-request shard hash list on heap so multiple workers
             * don't clobber each other. 17 KB worst case. */
            char (*shard_hashes)[17] = (char (*)[17])malloc(
                (size_t)MANIFEST_MAX_SHARDS * 17);
            if (!shard_hashes) {
                http_send(cfd, 500, "{\"error\":\"oom\"}");
                compat_close_socket(cfd); return;
            }
            shard_collect_ctx ctx = {
                shard_hashes, MANIFEST_MAX_SHARDS, 0
            };
            manifest_each_shard(mj, shard_collect_cb, &ctx);
            if (ctx.count == 0) {
                free(shard_hashes);
                http_send(cfd, 500,
                    "{\"error\":\"no shards in manifest\"}");
                compat_close_socket(cfd); return;
            }

            size_t slice_bytes = (size_t)r_cnt * elem;
            char *slice_buf = malloc(slice_bytes);
            if (!slice_buf) {
                free(shard_hashes);
                http_send(cfd, 500, "{\"error\":\"oom\"}");
                compat_close_socket(cfd); return;
            }

            int   cur       = r_off;
            int   remaining = r_cnt;
            char *dst       = slice_buf;
            int   err       = 0;

            while (remaining > 0) {
                int sidx  = cur / ssize;
                int off_s = cur % ssize;
                if (sidx >= ctx.count) { err = 1; break; }

                int shard_len = ssize;
                if (sidx == ctx.count - 1) {
                    int last_start = sidx * ssize;
                    shard_len = total - last_start;
                }
                int take = shard_len - off_s;
                if (take > remaining) take = remaining;

                long scoff = storage_content_offset(
                    g_data_dir, shard_hashes[sidx]);
                char spath[512];
                if (scoff < 0 ||
                    storage_path(g_data_dir, shard_hashes[sidx],
                                 spath, sizeof(spath)) < 0) {
                    err = 1; break;
                }
                FILE *sf = fopen(spath, "rb");
                if (!sf) { err = 1; break; }
                fseek(sf, scoff + (long)off_s * (long)elem, SEEK_SET);
                size_t want = (size_t)take * elem;
                size_t got  = fread(dst, 1, want, sf);
                fclose(sf);
                if (got != want) { err = 1; break; }

                dst       += got;
                cur       += take;
                remaining -= take;
            }

            if (err) {
                free(slice_buf);
                free(shard_hashes);
                http_send(cfd, 500,
                    "{\"error\":\"shard read failed\"}");
                compat_close_socket(cfd); return;
            }

            note_served(hash);
            http_send_binary(cfd, "application/octet-stream",
                             slice_buf, (size_t)r_cnt * elem);
            free(slice_buf);
            free(shard_hashes);
            compat_close_socket(cfd); return;
        }

        /* Plain object: range within a single object's content payload. */
        StorageHeader hdr;
        if (storage_header(g_data_dir, hash, &hdr) < 0) {
            http_send(cfd, 500,
                "{\"error\":\"header parse failed\"}");
            compat_close_socket(cfd); return;
        }
        size_t elem = dtype_byte_size(hdr.dtype);
        if (elem == 0) elem = 1;

        long content_off = storage_content_offset(g_data_dir, hash);
        int  content_len = storage_content_len(g_data_dir, hash);
        if (content_off < 0 || content_len < 0) {
            http_send(cfd, 500, "{\"error\":\"storage error\"}");
            compat_close_socket(cfd); return;
        }
        int total_elements = content_len / (int)elem;
        if (r_off >= total_elements) {
            http_send(cfd, 416, "{\"error\":\"range not satisfiable\"}");
            compat_close_socket(cfd); return;
        }
        if (r_off + r_cnt > total_elements)
            r_cnt = total_elements - r_off;

        FILE *f = fopen(obj_path_buf, "rb");
        if (!f) {
            http_send(cfd, 500, "{\"error\":\"read error\"}");
            compat_close_socket(cfd); return;
        }
        long byte_start = content_off + (long)r_off * (long)elem;
        fseek(f, byte_start, SEEK_SET);
        size_t slice_bytes = (size_t)r_cnt * elem;
        char *slice_buf = malloc(slice_bytes);
        if (!slice_buf) {
            fclose(f);
            http_send(cfd, 500, "{\"error\":\"oom\"}");
            compat_close_socket(cfd); return;
        }
        size_t rd = fread(slice_buf, 1, slice_bytes, f);
        fclose(f);

        note_served(hash);
        http_send_binary(cfd, "application/octet-stream", slice_buf, rd);
        free(slice_buf);
        compat_close_socket(cfd); return;
    }

    /* Full object: stream the raw .obj file in bounded windows. */
    FILE *f = fopen(obj_path_buf, "rb");
    if (!f) {
        http_send(cfd, 500, "{\"error\":\"read error\"}");
        compat_close_socket(cfd); return;
    }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz < 0) {
        fclose(f);
        http_send(cfd, 500, "{\"error\":\"read error\"}");
        compat_close_socket(cfd); return;
    }

    /* Bump served_count before streaming — a client disconnecting mid-
     * transfer still consumed the object. */
    note_served(hash);

    http_send_binary_stream(cfd, "application/octet-stream",
                            f, (size_t)fsz);
    fclose(f);
    compat_close_socket(cfd);
}

static void *read_worker(void *ud)
{
    (void)ud;
    for (;;) {
        pthread_mutex_lock(&g_rq_lock);
        while (g_running && g_rq_head == g_rq_tail) {
            pthread_cond_wait(&g_rq_cond, &g_rq_lock);
        }
        if (!g_running && g_rq_head == g_rq_tail) {
            pthread_mutex_unlock(&g_rq_lock);
            break;
        }
        ReadJob job = g_read_queue[g_rq_head];
        g_rq_head = (g_rq_head + 1) % g_read_queue_cap;
        pthread_mutex_unlock(&g_rq_lock);

        serve_read_job(&job);
    }
    return NULL;
}

/*
 * Start the read-thread pool. Allocates the queue ring and spawns N worker
 * threads. Called once during startup, after g_read_pool_size has been
 * set from --read-threads. If size is 0, leaves g_read_threads / queue
 * NULL and the dispatch falls back to inline serving on main.
 */
static int read_pool_start(void)
{
    if (g_read_pool_size <= 0) {
        printf("[custodian] read pool disabled (--read-threads 0); "
               "heavy GETs will serve inline on main thread\n");
        return 0;
    }
    if (g_read_pool_size > READ_POOL_MAX)
        g_read_pool_size = READ_POOL_MAX;

    g_read_queue_cap = g_read_pool_size * READ_QUEUE_PER_WORKER;
    g_read_queue = (ReadJob *)calloc((size_t)g_read_queue_cap,
                                     sizeof(ReadJob));
    g_read_threads = (pthread_t *)calloc((size_t)g_read_pool_size,
                                         sizeof(pthread_t));
    if (!g_read_queue || !g_read_threads) {
        free(g_read_queue);
        free(g_read_threads);
        g_read_queue = NULL;
        g_read_threads = NULL;
        return -1;
    }
    for (int i = 0; i < g_read_pool_size; i++) {
        if (pthread_create(&g_read_threads[i], NULL,
                           read_worker, NULL) != 0) {
            /* Back out any threads we already spawned by flipping g_running
             * and broadcasting — but we haven't set g_running yet, so just
             * mark failure; workers already started will idle on the
             * condvar until shutdown. */
            return -1;
        }
    }
    printf("[custodian] read pool: %d worker(s), queue depth %d\n",
           g_read_pool_size, g_read_queue_cap);
    return 0;
}

static void read_pool_stop(void)
{
    if (g_read_pool_size <= 0 || !g_read_threads) return;
    pthread_mutex_lock(&g_rq_lock);
    pthread_cond_broadcast(&g_rq_cond);  /* wake workers to observe g_running=0 */
    pthread_mutex_unlock(&g_rq_lock);
    for (int i = 0; i < g_read_pool_size; i++) {
        pthread_join(g_read_threads[i], NULL);
    }
    free(g_read_queue);
    free(g_read_threads);
    g_read_queue   = NULL;
    g_read_threads = NULL;
}

static void handle_http(compat_socket_t cfd)
{
    /* Bound recv/send time so a slow client can't stall the MQTT event loop */
    struct timeval client_tv = {10, 0};
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO,
               COMPAT_SOCKOPT_CAST(&client_tv), sizeof(client_tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO,
               COMPAT_SOCKOPT_CAST(&client_tv), sizeof(client_tv));

    /* Static: avoids 256KB on the stack; safe because server is single-threaded */
    static char req[HTTP_BUF_SZ];
    int n = http_recv_full(cfd, req, sizeof(req), HTTP_MAX_BODY_SZ);
    if (n == -2) {
        http_send(cfd, 413, "{\"error\":\"payload too large\"}");
        compat_close_socket(cfd); return;
    }
    if (n <= 0) { compat_close_socket(cfd); return; }

    char method[8], path[256];
    if (sscanf(req, "%7s %255s", method, path) != 2) {
        compat_close_socket(cfd); return;
    }

    /* GET / — role-tailored landing page */
    if (strcmp(method, "GET") == 0 && strcmp(path, "/") == 0) {
        http_send_html(cfd, (const char *)ui_html, (size_t)ui_html_len);
        compat_close_socket(cfd); return;
    }

    /* GET /health */
    if (strcmp(method, "GET") == 0 && strcmp(path, "/health") == 0) {
        int approved = 0;
        for (int i = 0; i < g_item_count; i++)
            if (g_items[i].status == ITEM_APPROVED) approved++;
        char body[256];
        snprintf(body, sizeof(body),
            "{\"status\":\"ok\",\"name\":\"%s\","
             "\"items\":%d,\"approved\":%d}",
            g_agent_name, g_item_count, approved);
        http_send(cfd, 200, body);
        compat_close_socket(cfd); return;
    }

    /* GET /pool — list all data items (shards are internal, excluded) */
    if (strcmp(method, "GET") == 0 && strcmp(path, "/pool") == 0) {
        char body[HTTP_BUF_SZ / 2];
        int pos = 0, n;
        n = snprintf(body, sizeof(body), "[");
        if (n > 0 && (size_t)n < sizeof(body)) pos = n;
        int first = 1;
        for (int i = 0; i < g_item_count; i++) {
            const DataItem *it = &g_items[i];
            if (it->status == ITEM_SHARD) continue;
            if (!first) {
                n = snprintf(body + pos, sizeof(body) - (size_t)pos, ",");
                if (n > 0 && (size_t)(pos + n) < sizeof(body)) pos += n;
            }
            first = 0;

            /* Detect manifests and include shard_count */
            char extra[64] = "";
            char probe[256];
            int pn = storage_get(g_data_dir, it->hash, probe, sizeof(probe) - 1);
            if (pn > 18 && strncmp(probe, "{\"type\":\"manifest\"", 18) == 0) {
                probe[pn] = '\0';
                int sc = 0;
                const char *scp = strstr(probe, "\"shard_count\":");
                if (scp) sc = atoi(scp + 14);
                snprintf(extra, sizeof(extra),
                         ",\"manifest\":true,\"shard_count\":%d", sc);
            }

            n = snprintf(body + pos, sizeof(body) - (size_t)pos,
                "{\"hash\":\"%s\",\"name\":\"%s\","
                 "\"author\":\"%s\",\"n_samples\":%d,"
                 "\"status\":\"%s\",\"served\":%d%s}",
                it->hash, it->name, it->author, it->n_samples,
                it->status == ITEM_APPROVED ? "approved"
                : it->status == ITEM_REJECTED ? "rejected" : "pending",
                it->served_count, extra);
            if (n > 0 && (size_t)(pos + n) < sizeof(body)) pos += n;
        }
        snprintf(body + pos, sizeof(body) - (size_t)pos, "]");
        http_send(cfd, 200, body);
        compat_close_socket(cfd); return;
    }

    /* GET /objects/<hash>[?offset=N&count=M] — serve stored NebulaDisk object to Workers
     * Without query params: returns the full .obj file (NebulaDisk binary).
     * With offset/count: returns a slice of the raw float32 content payload. */
    if (strcmp(method, "GET") == 0 &&
        strncmp(path, "/objects/", 9) == 0) {
        const char *hash = path + 9;
        /* Copy the 16-hex hash into clean_hash, stopping early on query
         * or subpath delimiters so the checks after the loop can disambiguate
         * /objects/<hash>, /objects/<hash>?query, /objects/<hash>/info. The
         * previous form bounded on j<16 first, which skipped the '?' that
         * follows an exactly-16-char hash — query params were never parsed. */
        char clean_hash[17] = {0};
        const char *qstr = NULL;
        int j = 0;
        while (j < 16 && hash[j]
               && hash[j] != '?' && hash[j] != '/') {
            clean_hash[j] = hash[j];
            j++;
        }
        clean_hash[j] = '\0';

        int is_info = 0;
        if (hash[j] == '?') {
            qstr = hash + j + 1;
        } else if (hash[j] == '/') {
            is_info = (strncmp(hash + j + 1, "info", 4) == 0);
        }

        if (!storage_exists(g_data_dir, clean_hash)) {
            http_send(cfd, 404, "{\"error\":\"not found\"}");
            compat_close_socket(cfd); return;
        }

        /* /info serves metadata for every object regardless of approval
         * status — dtype, shape, and status leak no content, and Workers
         * poll it to pivot from pending to approved without scanning /pool. */
        if (is_info) {
            DataItem *it = item_find(clean_hash);
            const char *status = item_status_str(it ? it->status : -1);
            int manifest = is_manifest_hash(clean_hash);

            char resp[2048];
            int  n = 0;

            if (manifest) {
                char mj[MANIFEST_MAX_SHARDS * 20 + 512];
                int mjn = storage_get(g_data_dir, clean_hash,
                                      mj, sizeof(mj));
                if (mjn <= 0) {
                    http_send(cfd, 500,
                        "{\"error\":\"manifest read failed\"}");
                    compat_close_socket(cfd); return;
                }
                char mname[64]  = "";
                char mdtype[16] = "f32";
                http_json_str(mj, "name",  mname,  sizeof(mname));
                http_json_str(mj, "dtype", mdtype, sizeof(mdtype));
                int total    = json_int_field(mj, "total_floats");
                int scount   = json_int_field(mj, "shard_count");
                int ssize    = json_int_field(mj, "shard_float_count");
                int features = json_int_field(mj, "features");
                if (total < 0)    total    = 0;
                if (scount < 0)   scount   = 0;
                if (ssize  < 0)   ssize    = SHARD_FLOAT_COUNT;
                if (features <= 0) features = 1;

                /* Prefer the manifest's actual shape array if present —
                 * reports the real N-D geometry instead of flattening to
                 * 2-D. Falls back to the features-derived [rows,features]
                 * for older manifests that predate the shape field. */
                uint32_t mshape[STORAGE_MAX_NDIMS];
                int      mndims = json_int_array(mj, "shape",
                                                 mshape, STORAGE_MAX_NDIMS);
                char shape_str[128];
                if (mndims > 0) {
                    shape_to_json(mshape, mndims, shape_str, sizeof(shape_str));
                } else {
                    int rows = (features > 0) ? total / features : total;
                    snprintf(shape_str, sizeof(shape_str),
                             "[%d,%d]", rows, features);
                }

                n = snprintf(resp, sizeof(resp),
                    "{\"hash\":\"%s\",\"name\":\"%s\","
                     "\"is_manifest\":true,\"dtype\":\"%s\","
                     "\"shape\":%s,\"total_elements\":%d,"
                     "\"shard_count\":%d,\"shard_size\":%d,"
                     "\"status\":\"%s\"}",
                    clean_hash, mname, mdtype,
                    shape_str, total, scount, ssize, status);
            } else {
                StorageHeader hdr;
                if (storage_header(g_data_dir, clean_hash, &hdr) < 0) {
                    http_send(cfd, 500,
                        "{\"error\":\"header parse failed\"}");
                    compat_close_socket(cfd); return;
                }
                size_t elem = dtype_byte_size(hdr.dtype);
                int total = (elem > 0)
                    ? hdr.content_len / (int)elem
                    : hdr.content_len;

                const char *dtname = dtype_to_str(hdr.dtype);
                if (hdr.dtype == STORAGE_DTYPE_TEXT) dtname = "text";
                if (hdr.dtype == STORAGE_DTYPE_NONE) dtname = "none";

                char shape_buf[128] = "[]";
                if (hdr.ndims > 0) {
                    int sp = snprintf(shape_buf, sizeof(shape_buf), "[");
                    for (int i = 0; i < hdr.ndims; i++) {
                        sp += snprintf(shape_buf + sp,
                                       sizeof(shape_buf) - (size_t)sp,
                                       "%s%u",
                                       i == 0 ? "" : ",", hdr.shape[i]);
                    }
                    snprintf(shape_buf + sp,
                             sizeof(shape_buf) - (size_t)sp, "]");
                }

                n = snprintf(resp, sizeof(resp),
                    "{\"hash\":\"%s\",\"author\":\"%s\","
                     "\"is_manifest\":false,\"dtype\":\"%s\","
                     "\"shape\":%s,\"total_elements\":%d,"
                     "\"content_bytes\":%d,\"status\":\"%s\"}",
                    clean_hash, hdr.author, dtname, shape_buf,
                    total, hdr.content_len, status);
            }
            (void)n;
            http_send(cfd, 200, resp);
            compat_close_socket(cfd); return;
        }

        /* Approval gate — under the items lock so we don't race with a
         * concurrent approval cascade flipping status. Snapshot the flag
         * and release before doing I/O. */
        {
            int approved = 1;
            pthread_mutex_lock(&g_items_lock);
            DataItem *auth_it = item_find(clean_hash);
            if (auth_it && auth_it->status != ITEM_APPROVED) approved = 0;
            pthread_mutex_unlock(&g_items_lock);
            if (!approved) {
                http_send(cfd, 403, "{\"error\":\"not approved\"}");
                compat_close_socket(cfd); return;
            }
        }

        /* Parse optional offset= and count= query parameters */
        int range_offset = -1, range_count = -1;
        if (qstr) {
            const char *op = strstr(qstr, "offset=");
            const char *cp = strstr(qstr, "count=");
            if (op) range_offset = atoi(op + 7);
            if (cp) range_count  = atoi(cp + 6);
        }

        /* Hand off to the read-thread pool (or serve inline if the pool
         * is disabled / queue is full). Below this point, cfd ownership
         * is transferred — no further writes from this thread. */
        ReadJob job;
        job.cfd          = cfd;
        memcpy(job.clean_hash, clean_hash, 17);
        job.range_offset = (range_offset >= 0 && range_count > 0)
                           ? range_offset : -1;
        job.range_count  = (range_offset >= 0 && range_count > 0)
                           ? range_count : 0;

        if (g_read_pool_size <= 0 || g_read_queue == NULL) {
            serve_read_job(&job);
            return;
        }
        if (read_queue_push(job.cfd, job.clean_hash,
                            job.range_offset, job.range_count) < 0) {
            http_send(cfd, 503, "{\"error\":\"read queue full\"}");
            compat_close_socket(cfd);
        }
        return;
    }

    /*
     * POST /ingest/begin  — open a chunked-ingest session.
     *
     * Body (JSON):
     *   {"name": "dataset-label", "dtype": "f32|f64|u8", "features": N}
     *
     * Returns:
     *   {"session":"<16hex>","shard_size":8192,"dtype":"...","features":N}
     *
     * The caller then streams raw dtype-sized bytes via /ingest/chunk and
     * finalizes with /ingest/commit. Sessions are in-memory only — a
     * Custodian restart abandons in-flight uploads.
     */
    if (strcmp(method, "POST") == 0 && strcmp(path, "/ingest/begin") == 0) {
        char *body_start = strstr(req, "\r\n\r\n");
        if (!body_start) {
            http_send(cfd, 400, "{\"error\":\"no body\"}");
            compat_close_socket(cfd); return;
        }
        body_start += 4;

        char name[64]      = "unnamed";
        char dtype_str[16] = "f32";
        json_str(body_start, "name",  name,      sizeof(name));
        json_str(body_start, "dtype", dtype_str, sizeof(dtype_str));
        int features = json_int_field(body_start, "features");
        if (features < 1) features = 1;

        int dtype = dtype_from_str(dtype_str);
        if (dtype < 0) {
            http_send(cfd, 400,
                "{\"error\":\"dtype must be one of f32, f64, u8\"}");
            compat_close_socket(cfd); return;
        }
        size_t elem = dtype_byte_size(dtype);

        /* Optional N-D shape. If present, commit will validate that
         * product(shape) * elem_size equals the accumulated byte count
         * and store it verbatim in the manifest. */
        uint32_t user_shape[STORAGE_MAX_NDIMS];
        int      user_ndims = json_int_array(body_start, "shape",
                                             user_shape, STORAGE_MAX_NDIMS);
        if (user_ndims == 0) user_ndims = -1;  /* empty array == no shape */

        IngestSession *s = session_alloc();
        if (!s) {
            http_send(cfd, 503,
                "{\"error\":\"no session slot available\"}");
            compat_close_socket(cfd); return;
        }

        s->shard_buf_bytes = SHARD_FLOAT_COUNT * (int)elem;
        s->shard_buf       = (char *)malloc((size_t)s->shard_buf_bytes);
        s->shard_cap       = MANIFEST_MAX_SHARDS;
        s->shard_hashes    = (char (*)[17])malloc((size_t)s->shard_cap * 17);
        if (!s->shard_buf || !s->shard_hashes) {
            session_free(s);
            http_send(cfd, 500, "{\"error\":\"oom\"}");
            compat_close_socket(cfd); return;
        }

        s->dtype          = dtype;
        s->elem_size      = elem;
        s->features       = features;
        s->user_ndims     = (user_ndims > 0) ? user_ndims : 0;
        if (s->user_ndims > 0)
            memcpy(s->user_shape, user_shape,
                   (size_t)s->user_ndims * sizeof(uint32_t));
        s->shard_fill     = 0;
        s->shard_count    = 0;
        s->total_bytes    = 0;
        s->next_seq       = 0;
        s->started_at     = time(NULL);
        s->touched_at     = s->started_at;
        snprintf(s->name,   sizeof(s->name),   "%s", name);
        snprintf(s->author, sizeof(s->author), "%s", g_agent_name);
        session_generate_id(s->id);
        s->in_use = 1;

        char resp[256];
        snprintf(resp, sizeof(resp),
            "{\"session\":\"%s\",\"shard_size\":%d,"
             "\"dtype\":\"%s\",\"features\":%d}",
            s->id, SHARD_FLOAT_COUNT,
            dtype_to_str(dtype), features);
        http_send(cfd, 201, resp);
        compat_close_socket(cfd); return;
    }

    /*
     * POST /ingest/chunk?session=<id>&seq=<n>  — append raw bytes to session.
     *
     * Body: raw dtype-sized payload (application/octet-stream). Length must
     * be a multiple of the session's elem_size. `seq` must equal the
     * session's next expected seq (strict ordering, starts at 0).
     *
     * Bytes beyond the 256 KB request buffer are streamed directly off the
     * socket into the session's shard buffer so chunks can be larger than
     * HTTP_BUF_SZ.
     */
    if (strcmp(method, "POST") == 0 &&
        strncmp(path, "/ingest/chunk", 13) == 0 &&
        (path[13] == '?' || path[13] == '\0')) {

        char session_id[17] = {0};
        int  seq = -1;
        const char *qstart = strchr(path, '?');
        if (qstart) {
            const char *sp   = strstr(qstart, "session=");
            const char *seqp = strstr(qstart, "seq=");
            if (sp) {
                sp += 8;
                int i = 0;
                while (*sp && *sp != '&' && i < 16) session_id[i++] = *sp++;
            }
            if (seqp) seq = atoi(seqp + 4);
        }

        IngestSession *s = session_find(session_id);
        if (!s) {
            http_send(cfd, 404, "{\"error\":\"session not found\"}");
            compat_close_socket(cfd); return;
        }
        if (seq != s->next_seq) {
            char err[160];
            snprintf(err, sizeof(err),
                "{\"error\":\"seq out of order\","
                 "\"expected\":%d,\"got\":%d}",
                s->next_seq, seq);
            http_send(cfd, 400, err);
            compat_close_socket(cfd); return;
        }

        const char *cl = strstr(req, "Content-Length:");
        if (!cl) cl = strstr(req, "content-length:");
        int content_length = cl ? atoi(cl + 15) : 0;
        if (content_length <= 0) {
            http_send(cfd, 400, "{\"error\":\"content-length required\"}");
            compat_close_socket(cfd); return;
        }
        if (content_length > HTTP_MAX_BODY_SZ) {
            http_send(cfd, 413, "{\"error\":\"chunk too large\"}");
            compat_close_socket(cfd); return;
        }
        if ((content_length % (int)s->elem_size) != 0) {
            http_send(cfd, 400,
                "{\"error\":\"chunk length not multiple of dtype size\"}");
            compat_close_socket(cfd); return;
        }

        int max_total    = MANIFEST_MAX_SHARDS * SHARD_FLOAT_COUNT;
        int new_elements = content_length / (int)s->elem_size;
        int cur_elements = s->total_bytes / (int)s->elem_size;
        if (cur_elements + new_elements > max_total) {
            http_send(cfd, 413,
                "{\"error\":\"would exceed session capacity\"}");
            compat_close_socket(cfd); return;
        }

        char *hdr_end = strstr(req, "\r\n\r\n");
        if (!hdr_end) {
            http_send(cfd, 400, "{\"error\":\"malformed request\"}");
            compat_close_socket(cfd); return;
        }
        const char *body_start = hdr_end + 4;
        int body_in_buf = n - (int)(body_start - req);
        if (body_in_buf < 0) body_in_buf = 0;
        if (body_in_buf > content_length) body_in_buf = content_length;

        /* Once we start ingesting bytes for this chunk, any partial failure
         * leaves the session in an unrecoverable state — retrying the same
         * seq would double-ingest whatever was already absorbed. Invalidate
         * the session on any mid-chunk failure; the caller must start a
         * fresh session via /ingest/begin. */
        if (body_in_buf > 0 &&
            session_ingest_bytes(s, body_start, (size_t)body_in_buf) < 0) {
            session_free(s);
            http_send(cfd, 500,
                "{\"error\":\"shard storage failed\",\"session\":\"invalidated\"}");
            compat_close_socket(cfd); return;
        }

        int body_remaining = content_length - body_in_buf;
        while (body_remaining > 0) {
            char tmp[16384];
            int want = (body_remaining < (int)sizeof(tmp))
                       ? body_remaining : (int)sizeof(tmp);
            int got = (int)recv(cfd, tmp, (size_t)want, 0);
            if (got <= 0) {
                session_free(s);
                http_send(cfd, 400,
                    "{\"error\":\"body recv failed\",\"session\":\"invalidated\"}");
                compat_close_socket(cfd); return;
            }
            if (session_ingest_bytes(s, tmp, (size_t)got) < 0) {
                session_free(s);
                http_send(cfd, 500,
                    "{\"error\":\"shard storage failed\",\"session\":\"invalidated\"}");
                compat_close_socket(cfd); return;
            }
            body_remaining -= got;
        }

        s->next_seq++;
        s->touched_at = time(NULL);

        char resp[256];
        int total_after = s->total_bytes / (int)s->elem_size;
        snprintf(resp, sizeof(resp),
            "{\"seq\":%d,\"accepted\":true,"
             "\"received_elements\":%d,\"total_elements\":%d,"
             "\"shards_flushed\":%d}",
            seq, new_elements, total_after, s->shard_count);
        http_send(cfd, 200, resp);
        compat_close_socket(cfd); return;
    }

    /*
     * POST /ingest/commit?session=<id>  — finalize an ingest session.
     *
     * Flushes any trailing partial shard, builds a manifest referencing all
     * collected shard hashes, stores it, submits it to the Sentient for
     * quarantine, and frees the session. Shards bypass quarantine — only
     * the manifest is an approvable unit.
     */
    if (strcmp(method, "POST") == 0 &&
        strncmp(path, "/ingest/commit", 14) == 0 &&
        (path[14] == '?' || path[14] == '\0')) {

        char session_id[17] = {0};
        const char *qstart = strchr(path, '?');
        if (qstart) {
            const char *sp = strstr(qstart, "session=");
            if (sp) {
                sp += 8;
                int i = 0;
                while (*sp && *sp != '&' && i < 16) session_id[i++] = *sp++;
            }
        }

        IngestSession *s = session_find(session_id);
        if (!s) {
            http_send(cfd, 404, "{\"error\":\"session not found\"}");
            compat_close_socket(cfd); return;
        }
        if (s->total_bytes == 0) {
            session_free(s);
            http_send(cfd, 400, "{\"error\":\"session has no data\"}");
            compat_close_socket(cfd); return;
        }
        /* Every accepted chunk's content_length was validated as a multiple
         * of elem_size, so total_bytes is also a multiple — no rounding. */
        int total_elements = s->total_bytes / (int)s->elem_size;

        if (session_flush_shard(s) < 0) {
            session_free(s);
            http_send(cfd, 500,
                "{\"error\":\"final shard storage failed\"}");
            compat_close_socket(cfd); return;
        }

        /* Resolve the final shape using the same precedence rule as
         * /ingest: caller-supplied shape from begin() overrides the
         * features-derived 1-D/2-D fallback. */
        uint32_t final_shape[STORAGE_MAX_NDIMS];
        int      final_ndims = 0;
        int      rows;
        int      feats = s->features;
        if (s->user_ndims > 0) {
            uint64_t prod = 1;
            for (int i = 0; i < s->user_ndims; i++) prod *= s->user_shape[i];
            if (prod != (uint64_t)total_elements) {
                session_free(s);
                char err[160];
                snprintf(err, sizeof(err),
                    "{\"error\":\"shape product %llu does not match total elements %d\"}",
                    (unsigned long long)prod, total_elements);
                http_send(cfd, 400, err);
                compat_close_socket(cfd); return;
            }
            final_ndims = s->user_ndims;
            memcpy(final_shape, s->user_shape,
                   (size_t)final_ndims * sizeof(uint32_t));
            feats = (int)final_shape[final_ndims - 1];
            rows  = (feats > 0) ? (total_elements / feats) : total_elements;
        } else if (s->features > 1) {
            if ((total_elements % s->features) != 0) {
                session_free(s);
                http_send(cfd, 400,
                    "{\"error\":\"total elements not divisible by features\"}");
                compat_close_socket(cfd); return;
            }
            rows = total_elements / s->features;
            final_ndims = 2;
            final_shape[0] = (uint32_t)rows;
            final_shape[1] = (uint32_t)s->features;
        } else {
            rows = total_elements;
            final_ndims = 1;
            final_shape[0] = (uint32_t)total_elements;
        }
        (void)rows;  /* kept for parity with /ingest; not otherwise used here */

        /* Build the manifest. Carries dtype + logical shape so Workers can
         * interpret the dataset without fetching a shard first. */
        size_t mj_sz = 512 + (size_t)s->shard_count * 20;
        char *mj = (char *)malloc(mj_sz);
        if (!mj) {
            session_free(s);
            http_send(cfd, 500, "{\"error\":\"oom\"}");
            compat_close_socket(cfd); return;
        }
        char shape_str[128];
        shape_to_json(final_shape, final_ndims, shape_str, sizeof(shape_str));
        int mpos = snprintf(mj, mj_sz,
            "{\"type\":\"manifest\",\"name\":\"%s\","
             "\"dtype\":\"%s\",\"shape\":%s,"
             "\"total_floats\":%d,\"features\":%d,"
             "\"shard_float_count\":%d,\"shard_count\":%d,"
             "\"custodian_host\":\"%s\",\"custodian_port\":%u,"
             "\"shards\":[",
            s->name, dtype_to_str(s->dtype), shape_str,
            total_elements, feats,
            SHARD_FLOAT_COUNT, s->shard_count,
            "127.0.0.1", g_http_port);
        for (int i = 0; i < s->shard_count; i++) {
            if (mpos + 20 >= (int)mj_sz) {
                mj_sz *= 2;
                char *tmp = (char *)realloc(mj, mj_sz);
                if (!tmp) {
                    free(mj); session_free(s);
                    http_send(cfd, 500, "{\"error\":\"oom\"}");
                    compat_close_socket(cfd); return;
                }
                mj = tmp;
            }
            int sn = snprintf(mj + mpos, mj_sz - (size_t)mpos,
                "%s\"%s\"", i > 0 ? "," : "", s->shard_hashes[i]);
            if (sn > 0 && (size_t)(mpos + sn) < mj_sz) mpos += sn;
        }
        { int sn = snprintf(mj + mpos, mj_sz - (size_t)mpos, "]}");
          if (sn > 0 && (size_t)(mpos + sn) < mj_sz) mpos += sn; }

        char mhash[17];
        if (storage_put(g_data_dir, mj, (size_t)mpos,
                        STORAGE_OBJ_DATA, s->author, s->name, mhash) < 0) {
            free(mj); session_free(s);
            http_send(cfd, 500,
                "{\"error\":\"manifest storage failed\"}");
            compat_close_socket(cfd); return;
        }
        free(mj);

        /* Snapshot session fields before freeing so we can use them in the
         * response and Sentient submission without touching freed memory.
         * (`feats` was already resolved above by the shape-resolution block.) */
        int  total        = total_elements;
        int  scount       = s->shard_count;
        int  dtype_local  = s->dtype;
        char name_local[64];
        char author_local[64];
        snprintf(name_local,   sizeof(name_local),   "%s", s->name);
        snprintf(author_local, sizeof(author_local), "%s", s->author);

        DataItem *mit = item_find(mhash);
        if (!mit) {
            mit = item_add(mhash, name_local, author_local, total);
            if (!mit) {
                session_free(s);
                http_send(cfd, 503, "{\"error\":\"pool full\"}");
                compat_close_socket(cfd); return;
            }
        }

        {
            char chain_payload[256];
            int cp_len = snprintf(chain_payload, sizeof(chain_payload),
                "{\"hash\":\"%s\",\"name\":\"%s\","
                 "\"n_samples\":%d,\"shards\":%d}",
                mhash, name_local, total, scount);
            chain_append(&g_chain, CHAIN_TX_DATA_SUBMIT,
                         chain_payload, (size_t)cp_len);
        }

        char sentient_body[512];
        snprintf(sentient_body, sizeof(sentient_body),
            "{\"name\":\"%s\",\"hash\":\"%s\","
             "\"n_samples\":%d,\"author\":\"%s\"}",
            name_local, mhash, total, author_local);
        char sentient_resp[512];
        http_post(g_sentient_host, g_sentient_port,
                  "/data/submit", sentient_body,
                  sentient_resp, sizeof(sentient_resp));

        session_free(s);

        char resp[512];
        snprintf(resp, sizeof(resp),
            "{\"hash\":\"%s\",\"n_samples\":%d,"
             "\"dtype\":\"%s\",\"shape\":%s,"
             "\"status\":\"pending\",\"manifest\":true,\"shards\":%d}",
            mhash, total, dtype_to_str(dtype_local),
            shape_str, scount);
        printf("[custodian] committed session → manifest '%s'  samples=%d"
               "  dtype=%s  shape=%s  shards=%d  hash=%s\n",
               name_local, total, dtype_to_str(dtype_local),
               shape_str, scount, mhash);
        http_send(cfd, 201, resp);
        compat_close_socket(cfd); return;
    }

    /*
     * POST /ingest/manifest  — compose a manifest from existing object hashes.
     *
     * Body (JSON):
     *   {"name": "combined", "shards": ["hash_a","hash_b",...], "features": N}
     *
     * No raw data: each hash must already exist on disk, must be a leaf
     * object (not a nested manifest), and must share a dtype with the first.
     * A new manifest is stored and submitted to Sentient as its own
     * approvable unit — the referenced objects' own approval status is not
     * re-checked or reused.
     *
     * All shards must carry the same element count (the last may be smaller)
     * so the manifest's uniform-stride layout stays valid; heterogeneous
     * sizes would need a `shard_sizes[]` field and a range-GET rewrite.
     */
    if (strcmp(method, "POST") == 0 &&
        strcmp(path, "/ingest/manifest") == 0) {
        char *body_start = strstr(req, "\r\n\r\n");
        if (!body_start) {
            http_send(cfd, 400, "{\"error\":\"no body\"}");
            compat_close_socket(cfd); return;
        }
        body_start += 4;

        char name[64] = "unnamed";
        json_str(body_start, "name", name, sizeof(name));
        int features = json_int_field(body_start, "features");
        if (features < 1) features = 1;

        /* Optional N-D shape. Same precedence rule as /ingest: if present,
         * validated against the concatenated element count below and stored
         * verbatim in the manifest. */
        uint32_t user_shape[STORAGE_MAX_NDIMS];
        int      user_ndims = json_int_array(body_start, "shape",
                                             user_shape, STORAGE_MAX_NDIMS);

        static char compose_hashes[MANIFEST_MAX_SHARDS][17];
        shard_collect_ctx ctx = {
            compose_hashes, MANIFEST_MAX_SHARDS, 0
        };
        manifest_each_shard(body_start, shard_collect_cb, &ctx);
        if (ctx.count == 0) {
            http_send(cfd, 400,
                "{\"error\":\"shards array required\"}");
            compat_close_socket(cfd); return;
        }

        int   dtype          = -1;
        size_t elem          = 0;
        int   stride         = -1;  /* elements per shard (first sets it) */
        int   total_elements = 0;
        for (int i = 0; i < ctx.count; i++) {
            if (!storage_exists(g_data_dir, compose_hashes[i])) {
                char err[160];
                snprintf(err, sizeof(err),
                    "{\"error\":\"shard not found\",\"hash\":\"%.16s\"}",
                    compose_hashes[i]);
                http_send(cfd, 400, err);
                compat_close_socket(cfd); return;
            }
            if (is_manifest_hash(compose_hashes[i])) {
                char err[160];
                snprintf(err, sizeof(err),
                    "{\"error\":\"nested manifest not allowed\","
                     "\"hash\":\"%.16s\"}", compose_hashes[i]);
                http_send(cfd, 400, err);
                compat_close_socket(cfd); return;
            }
            StorageHeader hdr;
            if (storage_header(g_data_dir, compose_hashes[i], &hdr) < 0) {
                http_send(cfd, 500,
                    "{\"error\":\"header parse failed\"}");
                compat_close_socket(cfd); return;
            }
            if (i == 0) {
                dtype = hdr.dtype;
                elem  = dtype_byte_size(dtype);
                if (elem == 0) {
                    http_send(cfd, 400,
                        "{\"error\":\"first shard has unsupported dtype\"}");
                    compat_close_socket(cfd); return;
                }
            } else if (hdr.dtype != dtype) {
                char err[200];
                snprintf(err, sizeof(err),
                    "{\"error\":\"dtype mismatch\","
                     "\"expected\":\"%s\",\"hash\":\"%.16s\"}",
                    dtype_to_str(dtype), compose_hashes[i]);
                http_send(cfd, 400, err);
                compat_close_socket(cfd); return;
            }
            int shard_elts = hdr.content_len / (int)elem;
            if (i == 0) {
                stride = shard_elts;
            } else if (i < ctx.count - 1) {
                if (shard_elts != stride) {
                    char err[200];
                    snprintf(err, sizeof(err),
                        "{\"error\":\"non-uniform shard size\","
                         "\"expected\":%d,\"got\":%d,\"hash\":\"%.16s\"}",
                        stride, shard_elts, compose_hashes[i]);
                    http_send(cfd, 400, err);
                    compat_close_socket(cfd); return;
                }
            } else {
                if (shard_elts > stride) {
                    char err[200];
                    snprintf(err, sizeof(err),
                        "{\"error\":\"last shard larger than stride\","
                         "\"stride\":%d,\"got\":%d,\"hash\":\"%.16s\"}",
                        stride, shard_elts, compose_hashes[i]);
                    http_send(cfd, 400, err);
                    compat_close_socket(cfd); return;
                }
            }
            total_elements += shard_elts;
        }

        /* Resolve the authoritative shape. User shape overrides features. */
        uint32_t final_shape[STORAGE_MAX_NDIMS];
        int      final_ndims;
        int      rows;
        int      feats = features;
        if (user_ndims > 0) {
            uint64_t prod = 1;
            for (int i = 0; i < user_ndims; i++) prod *= user_shape[i];
            if (prod != (uint64_t)total_elements) {
                char err[160];
                snprintf(err, sizeof(err),
                    "{\"error\":\"shape product %llu does not match total elements %d\"}",
                    (unsigned long long)prod, total_elements);
                http_send(cfd, 400, err);
                compat_close_socket(cfd); return;
            }
            final_ndims = user_ndims;
            memcpy(final_shape, user_shape,
                   (size_t)final_ndims * sizeof(uint32_t));
            feats = (int)final_shape[final_ndims - 1];
            rows  = (feats > 0) ? total_elements / feats : total_elements;
        } else if (features > 1) {
            if ((total_elements % features) != 0) {
                http_send(cfd, 400,
                    "{\"error\":\"total elements not divisible by features\"}");
                compat_close_socket(cfd); return;
            }
            rows = total_elements / features;
            final_ndims = 2;
            final_shape[0] = (uint32_t)rows;
            final_shape[1] = (uint32_t)features;
        } else {
            rows = total_elements;
            final_ndims = 1;
            final_shape[0] = (uint32_t)total_elements;
        }
        (void)rows;  /* kept for parity with /ingest; not otherwise used here */

        size_t mj_sz = 512 + (size_t)ctx.count * 20;
        char *mj = (char *)malloc(mj_sz);
        if (!mj) {
            http_send(cfd, 500, "{\"error\":\"oom\"}");
            compat_close_socket(cfd); return;
        }
        char shape_str[128];
        shape_to_json(final_shape, final_ndims, shape_str, sizeof(shape_str));
        int mpos = snprintf(mj, mj_sz,
            "{\"type\":\"manifest\",\"name\":\"%s\","
             "\"dtype\":\"%s\",\"shape\":%s,"
             "\"total_floats\":%d,\"features\":%d,"
             "\"shard_float_count\":%d,\"shard_count\":%d,"
             "\"composed\":true,"
             "\"custodian_host\":\"%s\",\"custodian_port\":%u,"
             "\"shards\":[",
            name, dtype_to_str(dtype), shape_str,
            total_elements, feats,
            stride, ctx.count,
            "127.0.0.1", g_http_port);
        for (int i = 0; i < ctx.count; i++) {
            if (mpos + 20 >= (int)mj_sz) {
                mj_sz *= 2;
                char *tmp = (char *)realloc(mj, mj_sz);
                if (!tmp) {
                    free(mj);
                    http_send(cfd, 500, "{\"error\":\"oom\"}");
                    compat_close_socket(cfd); return;
                }
                mj = tmp;
            }
            int sn = snprintf(mj + mpos, mj_sz - (size_t)mpos,
                "%s\"%s\"", i > 0 ? "," : "", compose_hashes[i]);
            if (sn > 0 && (size_t)(mpos + sn) < mj_sz) mpos += sn;
        }
        { int sn = snprintf(mj + mpos, mj_sz - (size_t)mpos, "]}");
          if (sn > 0 && (size_t)(mpos + sn) < mj_sz) mpos += sn; }

        char mhash[17];
        if (storage_put(g_data_dir, mj, (size_t)mpos,
                        STORAGE_OBJ_DATA, g_agent_name, name, mhash) < 0) {
            free(mj);
            http_send(cfd, 500, "{\"error\":\"manifest storage failed\"}");
            compat_close_socket(cfd); return;
        }
        free(mj);

        DataItem *mit = item_find(mhash);
        if (!mit) {
            mit = item_add(mhash, name, g_agent_name, total_elements);
            if (!mit) {
                http_send(cfd, 503, "{\"error\":\"pool full\"}");
                compat_close_socket(cfd); return;
            }
        }

        /* Flip the referenced objects to ITEM_SHARD so the manifest's
         * approval cascades to them. Previously they may have been
         * APPROVED in their own right — that's fine, cascade will re-flip
         * them to APPROVED when the composed manifest is approved.
         *
         * Leaving them as their current status would work too (range-GET
         * doesn't re-check shard approval), but ITEM_SHARD matches the
         * invariant the rest of the code assumes for manifest members. */
        for (int i = 0; i < ctx.count; i++) {
            DataItem *sit = item_find(compose_hashes[i]);
            if (sit && sit->status != ITEM_SHARD) {
                sit->status = ITEM_SHARD;
                meta_write(sit);
            }
        }

        {
            char chain_payload[256];
            int cp_len = snprintf(chain_payload, sizeof(chain_payload),
                "{\"hash\":\"%s\",\"name\":\"%s\","
                 "\"n_samples\":%d,\"shards\":%d,\"composed\":true}",
                mhash, name, total_elements, ctx.count);
            chain_append(&g_chain, CHAIN_TX_DATA_SUBMIT,
                         chain_payload, (size_t)cp_len);
        }

        char sentient_body[512];
        snprintf(sentient_body, sizeof(sentient_body),
            "{\"name\":\"%s\",\"hash\":\"%s\","
             "\"n_samples\":%d,\"author\":\"%s\"}",
            name, mhash, total_elements, g_agent_name);
        char sentient_resp[512];
        http_post(g_sentient_host, g_sentient_port,
                  "/data/submit", sentient_body,
                  sentient_resp, sizeof(sentient_resp));

        char resp[512];
        snprintf(resp, sizeof(resp),
            "{\"hash\":\"%s\",\"n_samples\":%d,"
             "\"dtype\":\"%s\",\"shape\":%s,"
             "\"status\":\"pending\",\"manifest\":true,"
             "\"composed\":true,\"shards\":%d}",
            mhash, total_elements, dtype_to_str(dtype),
            shape_str, ctx.count);
        printf("[custodian] composed manifest '%s'  samples=%d"
               "  dtype=%s  shape=%s  shards=%d  hash=%s\n",
               name, total_elements, dtype_to_str(dtype),
               shape_str, ctx.count, mhash);
        http_send(cfd, 201, resp);
        compat_close_socket(cfd); return;
    }

    /*
     * POST /ingest  — accept raw data and transform into NebulaDisk tensor.
     *
     * Body (JSON):
     *   {"name": "dataset-label", "data": [1.0, 2.0, ...],
     *    "format": "json|csv", "features": N}
     *
     * If n_floats > SHARD_FLOAT_COUNT the payload is automatically split into
     * shards (raw float32 binary blobs) and a manifest object is created.
     * The manifest is submitted to Sentient for approval; shards bypass quarantine.
     */
    if (strcmp(method, "POST") == 0 && strcmp(path, "/ingest") == 0) {
        char *body_start = strstr(req, "\r\n\r\n");
        if (!body_start) {
            http_send(cfd, 400, "{\"error\":\"no body\"}");
            compat_close_socket(cfd); return;
        }
        body_start += 4;

        char name[64]      = "unnamed";
        char format[16]    = "json";
        char dtype_str[16] = "f32";
        json_str(body_start, "name",   name,      sizeof(name));
        json_str(body_start, "format", format,    sizeof(format));
        json_str(body_start, "dtype",  dtype_str, sizeof(dtype_str));
        int features = json_int_field(body_start, "features");
        if (features < 1) features = 1;

        int dtype = dtype_from_str(dtype_str);
        if (dtype < 0) {
            http_send(cfd, 400,
                "{\"error\":\"dtype must be one of f32, f64, u8\"}");
            compat_close_socket(cfd); return;
        }
        size_t elem_size = dtype_byte_size(dtype);

        /* Find the "data" field value */
        const char *data_start = strstr(body_start, "\"data\":");
        if (!data_start) {
            http_send(cfd, 400, "{\"error\":\"data field required\"}");
            compat_close_socket(cfd); return;
        }
        data_start += 7;
        while (*data_start == ' ') data_start++;

        /* Parse all floats — no per-object cap here */
        int max_floats = MANIFEST_MAX_SHARDS * SHARD_FLOAT_COUNT;
        float *floats = (float *)malloc((size_t)max_floats * sizeof(float));
        if (!floats) {
            http_send(cfd, 500, "{\"error\":\"oom\"}");
            compat_close_socket(cfd); return;
        }
        int n_floats = 0;
        if (strcmp(format, "csv") == 0) {
            if (*data_start == '"') data_start++;
            n_floats = parse_csv(data_start, floats, max_floats);
        } else {
            n_floats = parse_floats(data_start, floats, max_floats);
        }

        if (n_floats <= 0) {
            free(floats);
            http_send(cfd, 400, "{\"error\":\"no numeric data found\"}");
            compat_close_socket(cfd); return;
        }

        /* Resolve the authoritative storage shape. If the caller supplied
         * an explicit `shape` array, validate product(shape) == n_floats
         * and use it directly. Otherwise fall back to the legacy behavior:
         * 2-D [rows, features] when features>1, else 1-D [n_floats]. */
        uint32_t final_shape[STORAGE_MAX_NDIMS];
        int      final_ndims = 0;
        int      rows;
        int      user_ndims = json_int_array(body_start, "shape",
                                             final_shape, STORAGE_MAX_NDIMS);
        if (user_ndims > 0) {
            uint64_t prod = 1;
            for (int i = 0; i < user_ndims; i++) prod *= final_shape[i];
            if (prod != (uint64_t)n_floats) {
                free(floats);
                char err[160];
                snprintf(err, sizeof(err),
                    "{\"error\":\"shape product %llu does not match value count %d\"}",
                    (unsigned long long)prod, n_floats);
                http_send(cfd, 400, err);
                compat_close_socket(cfd); return;
            }
            final_ndims = user_ndims;
            /* Last dim becomes `features` for manifest/backward-compat fields;
             * `rows` = total / last-dim for display purposes. */
            features = (int)final_shape[user_ndims - 1];
            rows     = (features > 0) ? (n_floats / features) : n_floats;
        } else if (features > 1) {
            if ((n_floats % features) != 0) {
                free(floats);
                http_send(cfd, 400,
                    "{\"error\":\"value count not divisible by features\"}");
                compat_close_socket(cfd); return;
            }
            rows = n_floats / features;
            final_ndims  = 2;
            final_shape[0] = (uint32_t)rows;
            final_shape[1] = (uint32_t)features;
        } else {
            rows = n_floats;
            final_ndims  = 1;
            final_shape[0] = (uint32_t)n_floats;
        }

        /* Convert parsed float buffer into the target dtype (no-op for f32). */
        void *payload      = NULL;
        int   payload_owned = 0;
        int conv = convert_floats_to_dtype(floats, n_floats, dtype,
                                           &payload, &payload_owned);
        if (conv == -1) {
            free(floats);
            http_send(cfd, 400,
                "{\"error\":\"u8 value out of [0,255]\"}");
            compat_close_socket(cfd); return;
        }
        if (conv == -2) {
            free(floats);
            http_send(cfd, 500, "{\"error\":\"oom\"}");
            compat_close_socket(cfd); return;
        }

        char resp_hash[17];
        char resp[512];

        if (n_floats <= SHARD_FLOAT_COUNT) {
            /* ── Single object path ── */
            char hash[17];
            if (storage_put_shaped(g_data_dir, (const char *)payload,
                            (size_t)n_floats * elem_size,
                            STORAGE_OBJ_DATA, dtype,
                            final_ndims, final_shape,
                            g_agent_name, name, hash) < 0) {
                if (payload_owned) free(payload);
                free(floats);
                http_send(cfd, 500, "{\"error\":\"storage failed\"}");
                compat_close_socket(cfd); return;
            }
            DataItem *it = item_find(hash);
            if (!it) {
                it = item_add(hash, name, g_agent_name, n_floats);
                if (!it) {
                    if (payload_owned) free(payload);
                    free(floats);
                    http_send(cfd, 503, "{\"error\":\"pool full\"}");
                    compat_close_socket(cfd); return;
                }
            }

            /* Record ingestion in the transaction chain */
            char chain_payload[256];
            int cp_len = snprintf(chain_payload, sizeof(chain_payload),
                "{\"hash\":\"%s\",\"name\":\"%s\",\"n_samples\":%d}",
                hash, name, n_floats);
            chain_append(&g_chain, CHAIN_TX_DATA_SUBMIT,
                         chain_payload, (size_t)cp_len);

            char sentient_body[512];
            snprintf(sentient_body, sizeof(sentient_body),
                "{\"name\":\"%s\",\"hash\":\"%s\","
                 "\"n_samples\":%d,\"author\":\"%s\"}",
                name, hash, n_floats, g_agent_name);
            char sentient_resp[512];
            http_post(g_sentient_host, g_sentient_port,
                      "/data/submit", sentient_body,
                      sentient_resp, sizeof(sentient_resp));
            char shape_str[128];
            shape_to_json(final_shape, final_ndims, shape_str, sizeof(shape_str));
            snprintf(resp, sizeof(resp),
                "{\"hash\":\"%s\",\"n_samples\":%d,"
                 "\"dtype\":\"%s\",\"shape\":%s,"
                 "\"status\":\"pending\"}",
                hash, n_floats, dtype_to_str(dtype), shape_str);
            printf("[custodian] ingested '%s'  samples=%d  dtype=%s"
                   "  shape=%s  hash=%s\n",
                   name, n_floats, dtype_to_str(dtype),
                   shape_str, hash);
            snprintf(resp_hash, sizeof(resp_hash), "%s", hash);
        } else {
            /* ── Sharded manifest path ── */
            int n_shards = (n_floats + SHARD_FLOAT_COUNT - 1) / SHARD_FLOAT_COUNT;
            if (n_shards > MANIFEST_MAX_SHARDS) {
                if (payload_owned) free(payload);
                free(floats);
                http_send(cfd, 400, "{\"error\":\"dataset exceeds manifest capacity\"}");
                compat_close_socket(cfd); return;
            }

            /* Collect shard hashes */
            char (*shard_hashes)[17] = (char (*)[17])malloc(
                (size_t)n_shards * 17);
            if (!shard_hashes) {
                if (payload_owned) free(payload);
                free(floats);
                http_send(cfd, 500, "{\"error\":\"oom\"}");
                compat_close_socket(cfd); return;
            }

            const char *payload_bytes = (const char *)payload;
            for (int s = 0; s < n_shards; s++) {
                int shard_start = s * SHARD_FLOAT_COUNT;
                int shard_len   = (shard_start + SHARD_FLOAT_COUNT <= n_floats)
                                  ? SHARD_FLOAT_COUNT
                                  : n_floats - shard_start;
                char shard_name[80];
                snprintf(shard_name, sizeof(shard_name), "%s_shard_%d", name, s);

                char shash[17];
                uint32_t shard_shape[1] = { (uint32_t)shard_len };
                if (storage_put_shaped(g_data_dir,
                                payload_bytes + (size_t)shard_start * elem_size,
                                (size_t)shard_len * elem_size,
                                STORAGE_OBJ_DATA, dtype,
                                1, shard_shape,
                                g_agent_name, shard_name,
                                shash) < 0) {
                    free(shard_hashes);
                    if (payload_owned) free(payload);
                    free(floats);
                    http_send(cfd, 500, "{\"error\":\"shard storage failed\"}");
                    compat_close_socket(cfd); return;
                }
                memcpy(shard_hashes[s], shash, 17);

                /* Track shard as ITEM_SHARD — bypasses quarantine */
                DataItem *sit = item_find(shash);
                if (!sit) {
                    sit = item_add(shash, shard_name, g_agent_name, shard_len);
                    if (!sit) {
                        free(shard_hashes);
                        if (payload_owned) free(payload);
                        free(floats);
                        http_send(cfd, 503, "{\"error\":\"pool full\"}");
                        compat_close_socket(cfd); return;
                    }
                    sit->status = ITEM_SHARD;
                    meta_write(sit);
                }
            }

            /* Build manifest JSON. Carries dtype and the logical shape of the
             * joined dataset so Workers can interpret the payload without
             * fetching a shard first. */
            size_t mj_sz = 512 + (size_t)n_shards * 20;
            char *mj = (char *)malloc(mj_sz);
            if (!mj) {
                free(shard_hashes);
                if (payload_owned) free(payload);
                free(floats);
                http_send(cfd, 500, "{\"error\":\"oom\"}");
                compat_close_socket(cfd); return;
            }
            char shape_str[128];
            shape_to_json(final_shape, final_ndims, shape_str, sizeof(shape_str));
            int mpos = snprintf(mj, mj_sz,
                "{\"type\":\"manifest\",\"name\":\"%s\","
                 "\"dtype\":\"%s\",\"shape\":%s,"
                 "\"total_floats\":%d,\"features\":%d,"
                 "\"shard_float_count\":%d,\"shard_count\":%d,"
                 "\"custodian_host\":\"%s\",\"custodian_port\":%u,"
                 "\"shards\":[",
                name, dtype_to_str(dtype), shape_str,
                n_floats, features,
                SHARD_FLOAT_COUNT, n_shards,
                g_sentient_host[0] ? "127.0.0.1" : "127.0.0.1",
                g_http_port);
            for (int s = 0; s < n_shards; s++) {
                if (mpos + 20 >= (int)mj_sz) {
                    /* Grow manifest buffer */
                    mj_sz *= 2;
                    char *tmp = (char *)realloc(mj, mj_sz);
                    if (!tmp) {
                        free(mj); free(shard_hashes);
                        if (payload_owned) free(payload);
                        free(floats);
                        http_send(cfd, 500, "{\"error\":\"oom\"}");
                        compat_close_socket(cfd); return;
                    }
                    mj = tmp;
                }
                int sn = snprintf(mj + mpos, mj_sz - (size_t)mpos,
                    "%s\"%s\"", s > 0 ? "," : "", shard_hashes[s]);
                if (sn > 0 && (size_t)(mpos + sn) < mj_sz) mpos += sn;
            }
            { int sn = snprintf(mj + mpos, mj_sz - (size_t)mpos, "]}");
              if (sn > 0 && (size_t)(mpos + sn) < mj_sz) mpos += sn; }

            char mhash[17];
            if (storage_put(g_data_dir, mj, (size_t)mpos,
                            STORAGE_OBJ_DATA, g_agent_name, name, mhash) < 0) {
                free(mj); free(shard_hashes);
                if (payload_owned) free(payload);
                free(floats);
                http_send(cfd, 500, "{\"error\":\"manifest storage failed\"}");
                compat_close_socket(cfd); return;
            }
            free(mj);
            free(shard_hashes);

            DataItem *mit = item_find(mhash);
            if (!mit) {
                mit = item_add(mhash, name, g_agent_name, n_floats);
                if (!mit) {
                    if (payload_owned) free(payload);
                    free(floats);
                    http_send(cfd, 503, "{\"error\":\"pool full\"}");
                    compat_close_socket(cfd); return;
                }
            }

            /* Record ingestion in the transaction chain (manifest hash only;
             * shards are an internal storage artifact, not a submission). */
            {
                char chain_payload[256];
                int cp_len = snprintf(chain_payload, sizeof(chain_payload),
                    "{\"hash\":\"%s\",\"name\":\"%s\","
                     "\"n_samples\":%d,\"shards\":%d}",
                    mhash, name, n_floats, n_shards);
                chain_append(&g_chain, CHAIN_TX_DATA_SUBMIT,
                             chain_payload, (size_t)cp_len);
            }

            char sentient_body[512];
            snprintf(sentient_body, sizeof(sentient_body),
                "{\"name\":\"%s\",\"hash\":\"%s\","
                 "\"n_samples\":%d,\"author\":\"%s\"}",
                name, mhash, n_floats, g_agent_name);
            char sentient_resp[512];
            http_post(g_sentient_host, g_sentient_port,
                      "/data/submit", sentient_body,
                      sentient_resp, sizeof(sentient_resp));

            snprintf(resp, sizeof(resp),
                "{\"hash\":\"%s\",\"n_samples\":%d,"
                 "\"dtype\":\"%s\",\"shape\":%s,"
                 "\"status\":\"pending\",\"manifest\":true,\"shards\":%d}",
                mhash, n_floats, dtype_to_str(dtype),
                shape_str, n_shards);
            printf("[custodian] ingested manifest '%s'  samples=%d"
                   "  dtype=%s  shape=%s  shards=%d  hash=%s\n",
                   name, n_floats, dtype_to_str(dtype),
                   shape_str, n_shards, mhash);
            snprintf(resp_hash, sizeof(resp_hash), "%s", mhash);
        }

        if (payload_owned) free(payload);
        free(floats);
        http_send(cfd, 201, resp);
        compat_close_socket(cfd); return;
    }

    /*
     * POST /approve  body: {"hash": "<16hex>"}
     * Manually approve a pending item (for testing or admin use).
     */
    if (strcmp(method, "POST") == 0 && strcmp(path, "/approve") == 0) {
        char *body_start = strstr(req, "\r\n\r\n");
        if (!body_start) { http_send(cfd, 400, "{\"error\":\"no body\"}"); compat_close_socket(cfd); return; }
        body_start += 4;
        char hash[17] = {0};
        json_str(body_start, "hash", hash, sizeof(hash));
        if (hash[0] == '\0') {
            http_send(cfd, 400, "{\"error\":\"hash required\"}"); compat_close_socket(cfd); return;
        }
        on_approved(hash);
        http_send(cfd, 200, "{\"ok\":true}");
        compat_close_socket(cfd); return;
    }

    /* GET /peers */
    if (strcmp(method, "GET") == 0 && strcmp(path, "/peers") == 0) {
        char body[HTTP_BUF_SZ / 4];
        peer_list_json(&g_peers, body, sizeof(body));
        http_send(cfd, 200, body);
        compat_close_socket(cfd); return;
    }

    /* DELETE /objects/<hash> — remove object from disk and registry */
    if (strcmp(method, "DELETE") == 0 &&
        strncmp(path, "/objects/", 9) == 0) {
        const char *hash = path + 9;
        char clean_hash[17] = {0};
        int j = 0;
        while (hash[j] && hash[j] != '?' && j < 16) {
            clean_hash[j] = hash[j]; j++;
        }
        clean_hash[j] = '\0';

        if (!storage_exists(g_data_dir, clean_hash)) {
            http_send(cfd, 404, "{\"error\":\"not found\"}");
            compat_close_socket(cfd); return;
        }

        /* If this is a manifest, cascade-delete all its shards first */
        {
            char mj[MANIFEST_MAX_SHARDS * 20 + 512];
            int mj_len = storage_get(g_data_dir, clean_hash, mj, sizeof(mj) - 1);
            if (mj_len > 18 && strncmp(mj, "{\"type\":\"manifest\"", 18) == 0) {
                mj[mj_len] = '\0';
                /* Collect shard hashes before modifying g_items[] */
                char shard_list[MANIFEST_MAX_SHARDS][17];
                int  shard_list_n = 0;
                const char *p = strstr(mj, "\"shards\":[");
                if (p) {
                    p += 10;
                    while (*p && shard_list_n < MANIFEST_MAX_SHARDS) {
                        while (*p == ' ' || *p == ',') p++;
                        if (*p == ']' || *p == '\0') break;
                        if (*p == '"') {
                            p++;
                            int ci = 0;
                            while (*p && *p != '"' && ci < 16)
                                shard_list[shard_list_n][ci++] = *p++;
                            shard_list[shard_list_n][ci] = '\0';
                            if (*p == '"') p++;
                            if (ci == 16) shard_list_n++;
                        } else { p++; }
                    }
                }
                for (int s = 0; s < shard_list_n; s++) {
                    char sobj[512], smeta[512];
                    if (storage_path(g_data_dir, shard_list[s], sobj, sizeof(sobj)) == 0)
                        remove(sobj);
                    snprintf(smeta, sizeof(smeta), "%.255s/objects/%.2s/%.16s.meta",
                             g_data_dir, shard_list[s], shard_list[s]);
                    remove(smeta);
                    for (int k = 0; k < g_item_count; k++) {
                        if (strcmp(g_items[k].hash, shard_list[s]) == 0) {
                            int tail = g_item_count - k - 1;
                            if (tail > 0)
                                memmove(&g_items[k], &g_items[k + 1],
                                        (size_t)tail * sizeof(DataItem));
                            g_item_count--;
                            break;
                        }
                    }
                }
                printf("[custodian] deleted %d shard(s) for manifest %s\n",
                       shard_list_n, clean_hash);
            }
        }

        /* Remove manifest/object .obj and .meta files from disk */
        char obj_path[512];
        if (storage_path(g_data_dir, clean_hash,
                         obj_path, sizeof(obj_path)) == 0) {
            remove(obj_path);
        }
        char meta_fpath[512];
        snprintf(meta_fpath, sizeof(meta_fpath), "%s/objects/%.2s/%s.meta",
                 g_data_dir, clean_hash, clean_hash);
        remove(meta_fpath);

        /* Remove from in-memory registry by compacting the array */
        for (int i = 0; i < g_item_count; i++) {
            if (strcmp(g_items[i].hash, clean_hash) == 0) {
                int tail = g_item_count - i - 1;
                if (tail > 0)
                    memmove(&g_items[i], &g_items[i + 1],
                            (size_t)tail * sizeof(DataItem));
                g_item_count--;
                break;
            }
        }

        printf("[custodian] deleted  hash=%s\n", clean_hash);
        http_send(cfd, 200, "{\"ok\":true}");
        compat_close_socket(cfd); return;
    }

    /* GET /ledger/verify — shared handler */
    if (strcmp(method, "GET") == 0 && strcmp(path, "/ledger/verify") == 0) {
        ledger_http_serve_verify(cfd, &g_chain);
        compat_close_socket(cfd); return;
    }

    /* GET /ledger[?offset=N&limit=M] — shared handler */
    if (strcmp(method, "GET") == 0 &&
        (strcmp(path, "/ledger") == 0 ||
         strncmp(path, "/ledger?", 8) == 0)) {
        const char *qs = strchr(path, '?');
        ledger_http_serve_index(cfd, &g_chain, qs ? qs + 1 : NULL);
        compat_close_socket(cfd); return;
    }

    if (strcmp(method, "OPTIONS") == 0) {
        http_send(cfd, 200, "{}");
        compat_close_socket(cfd); return;
    }

    http_send(cfd, 404, "{\"error\":\"not found\"}");
    compat_close_socket(cfd);
}

/* ── CLI usage ───────────────────────────────────────────────────────── */

static void print_usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [--name NAME] [--broker HOST] [--broker-port PORT]\n"
        "          [--port HTTP_PORT] [--data-dir DIR]\n"
        "          [--sentient HOST] [--sentient-port PORT]\n"
        "          [--stale-after SECONDS] [--read-threads N]\n"
        "\n"
        "  --read-threads N  Number of worker threads serving heavy GETs\n"
        "                    (default %d, max %d, 0 disables the pool).\n",
        prog, READ_POOL_DEFAULT, READ_POOL_MAX);
}

/* ── main ────────────────────────────────────────────────────────────── */

int main(int argc, char *argv[])
{
    /* ── Parse CLI ── */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--name") == 0 && i + 1 < argc)
            g_agent_name = argv[++i];
        else if (strcmp(argv[i], "--broker") == 0 && i + 1 < argc)
            snprintf(g_broker_host, sizeof(g_broker_host), "%s", argv[++i]);
        else if (strcmp(argv[i], "--broker-port") == 0 && i + 1 < argc)
            g_broker_port = (uint16_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc)
            g_http_port = (uint16_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--data-dir") == 0 && i + 1 < argc)
            snprintf(g_data_dir, sizeof(g_data_dir), "%s", argv[++i]);
        else if (strcmp(argv[i], "--sentient") == 0 && i + 1 < argc)
            snprintf(g_sentient_host, sizeof(g_sentient_host), "%s", argv[++i]);
        else if (strcmp(argv[i], "--sentient-port") == 0 && i + 1 < argc)
            g_sentient_port = (uint16_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--stale-after") == 0 && i + 1 < argc)
            g_stale_after = (time_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--read-threads") == 0 && i + 1 < argc)
            g_read_pool_size = atoi(argv[++i]);
        else if (strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]); return 0;
        }
    }

    compat_winsock_init();

    signal(SIGINT,  on_signal);
    signal(SIGTERM, on_signal);

    /* ── Identity ── */
    identity_init(g_agent_name,
                  g_machine_hash_hex, g_machine_hash_bytes,
                  g_node_id_hex, g_identity_payload);
    printf("[custodian] identity  machine=%s  node=%s\n",
           g_machine_hash_hex, g_node_id_hex);

    /* ── Storage ── */
    ensure_data_dir();

    /* ── Transaction chain ── */
    if (chain_open(g_data_dir, g_agent_name, &g_chain) != 0) {
        fprintf(stderr, "[custodian] chain_open failed — refusing to start. "
                        "Inspect or remove %s/agents/%s/chain.binlog.\n",
                g_data_dir, g_agent_name);
        return 1;
    }
    printf("[custodian] chain  path=%s  next_tx_id=%llu\n",
           g_chain.path, (unsigned long long)g_chain.next_tx_id);

    /* ── Init tables ── */
    peer_table_init(&g_peers);
    memset(g_items, 0, sizeof(g_items));
    scan_and_restore();

    /* ── MQTT ── */
    if (mqtt_transport_init(&g_mqtt, g_broker_host, g_broker_port,
                             g_agent_name, g_http_port,
                             g_identity_payload) != 0) {
        fprintf(stderr, "[custodian] failed to connect to broker %s:%u\n",
                g_broker_host, g_broker_port);
        return 1;
    }

    /* ── HTTP server ── */
    g_http_fd = http_listen(g_http_port);
    if (g_http_fd == COMPAT_INVALID_SOCKET) {
        fprintf(stderr, "[custodian] failed to bind HTTP on port %u\n",
                g_http_port);
        mqtt_transport_close(&g_mqtt);
        return 1;
    }

    printf("[custodian] HTTP API on port %u\n", g_http_port);
    printf("[custodian] data-dir=%s  sentient=%s:%u  stale-after=%lds\n",
           g_data_dir, g_sentient_host, g_sentient_port,
           (long)g_stale_after);

    if (read_pool_start() < 0) {
        fprintf(stderr, "[custodian] read pool init failed\n");
        mqtt_transport_close(&g_mqtt);
        return 1;
    }

    /* ── Main loop ── */
    time_t last_heartbeat = 0;
    time_t last_stale     = 0;

    while (g_running) {
        time_t now = time(NULL);

        /* Wait up to 1 second for HTTP connections */
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(g_http_fd, &rfds);
        struct timeval tv = {1, 0};
        if (select(COMPAT_SELECT_NFDS(g_http_fd), &rfds, NULL, NULL, &tv) > 0 &&
            FD_ISSET(g_http_fd, &rfds)) {
            compat_socket_t cfd = accept(g_http_fd, NULL, NULL);
            if (cfd != COMPAT_INVALID_SOCKET) handle_http(cfd);
        }

        /* Sync MQTT I/O */
        mqtt_transport_sync(&g_mqtt, 0);

        /* Dispatch incoming MQTT messages */
        uint8_t pkt[NML_MAX_PROGRAM_LEN + 64];
        char    sender_ip[46];
        char    topic[128];
        int     pkt_len;
        while ((pkt_len = mqtt_transport_recv_ex(&g_mqtt, pkt,
                                                 sizeof(pkt), sender_ip,
                                                 topic)) > 0) {
            /* Plain JSON approval/rejection from Sentient */
            if (strcmp(topic, "nml/data/approve") == 0) {
                char hash[17] = {0};
                json_str((const char *)pkt, "hash", hash, sizeof(hash));
                if (hash[0]) on_approved(hash);
                continue;
            }
            if (strcmp(topic, "nml/data/reject") == 0) {
                char hash[17] = {0};
                json_str((const char *)pkt, "hash", hash, sizeof(hash));
                if (hash[0]) on_rejected(hash);
                continue;
            }

            /* NML wire-format messages (heartbeats, etc.) */
            int      type;
            char     pname[64];
            char     payload[NML_MAX_PROGRAM_LEN + 1];
            uint16_t pport;

            if (msg_parse(pkt, (size_t)pkt_len,
                          &type, pname, sizeof(pname),
                          &pport, payload, sizeof(payload)) != 0)
                continue;

            peer_upsert(&g_peers, pname,
                        sender_ip[0] ? sender_ip : NULL,
                        pport, NULL, now);
        }

        /* Heartbeat */
        if (now - last_heartbeat >= HEARTBEAT_INTERVAL_S) {
            uint8_t hb[256];
            int hb_len = msg_encode(hb, sizeof(hb), MSG_HEARTBEAT,
                                    g_agent_name, g_http_port,
                                    g_identity_payload);
            if (hb_len > 0)
                mqtt_transport_publish(&g_mqtt, MSG_HEARTBEAT,
                                       hb, (size_t)hb_len);
            last_heartbeat = now;
            peer_sweep(&g_peers, now, STALE_PEER_S);
        }

        /* Staleness check + bulk flush of deferred served_count writes */
        if (now - last_stale >= STALE_POLL_S) {
            check_staleness();
            session_sweep(now);
            flush_dirty_items();
            last_stale = now;
        }
    }

    printf("[custodian] shutting down\n");
    /* One final flush so per-read counts accumulated since the last sweep
     * are durably persisted before exit. */
    flush_dirty_items();
    read_pool_stop();
    for (int i = 0; i < MAX_INGEST_SESSIONS; i++) {
        if (g_sessions[i].in_use) session_free(&g_sessions[i]);
    }
    mqtt_transport_close(&g_mqtt);
    chain_close(&g_chain);
    if (g_http_fd != COMPAT_INVALID_SOCKET) compat_close_socket(g_http_fd);
    compat_winsock_cleanup();
    return 0;
}
