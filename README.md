# CalderaDB

CalderaDB is an access-aware, tiered NoSQL document database written in C11. It combines low-latency in-memory operations with durable append-only disk storage by automatically promoting frequently accessed ("hot") data and demoting colder records based on configurable eviction policies.

---

## Overview

CalderaDB provides high throughput and low-latency key-value/document operations via a two-tier storage hierarchy:
- **Hot Tier (Memory):** An in-memory hash table using FNV-1a hashing and LRU eviction, protected by `pthread_rwlock` for thread-safe concurrent reads and exclusive writes.
- **Cold Tier (Disk):** An append-only log file (`data.flux`) with 64-bit checksum verification per record and automated index reconstruction for crash recovery.
- **Storage Engine:** An adaptive coordinator that manages promotions (cold-to-hot on cache hits) and demotions (hot-to-cold upon reaching memory capacity).

---

## Architecture

```
+-------------------------------------------------------------+
|                           Client                            |
+-------------------------------------------------------------+
                              |
                              | TCP (Text Wire Protocol)
                              v
+-------------------------------------------------------------+
|                         TCP Server                          |
|         (Thread-safe connection handling, select/I/O)       |
+-------------------------------------------------------------+
                              |
                              v
+-------------------------------------------------------------+
|                       Storage Engine                        |
|            (Tier Coordinator, Promotion & Demotion)         |
+-------------------------------------------------------------+
            |                                     |
            v (Hot Hits / Writes)                 v (Cold Reads / Evictions)
+------------------------+           +------------------------+
|        Hot Tier        |           |       Cold Tier        |
|  (In-Memory Hash Table |           |  (Append-Only Log:     |
|   pthread_rwlock, LRU) |           |   data.flux + xxHash)  |
+------------------------+           +------------------------+
```

### Component Details
1. **TCP Server:** Bounded connection workers handling concurrent client requests and dispatching them to the storage coordinator.
2. **Storage Engine:** Routes `GET`, `SET`, and `DEL` operations between tiers. The engine records mutations in the disk log and evicts cached copies when the hot tier fills.
3. **Hot Tier:** Memory-resident store utilizing an open-addressed/chained hash table with automatic 2x resizing at 75% load factor and millisecond-accurate access tracking.
4. **Cold Tier:** Append-only log storage (`data.flux`) alongside an in-memory index. Write operations append binary records with trailing checksums; deletes are marked via tombstone index updates.

---

## Features

- **Tiered Storage Architecture:** Automatic data migration between RAM and disk based on access frequency.
- **Text-Based Wire Protocol:** Simple, human-readable TCP command interface compatible with `nc`, `telnet`, and standard client libraries.
- **Concurrent Access:** Hot tier concurrency managed via read/write locks (`pthread_rwlock_t`).
- **Data Integrity:** xxHash64 checksum embedded in every persisted record to catch data corruption.
- **Crash Recovery:** Fast startup recovery scanning `data.flux` to rebuild the index table.
- **Cold Tier Compaction:** Garbage collection and reclamation of space from superseded or deleted records.
- **Dynamic Hash Table:** FNV-1a hash distribution with dynamic rehashing at 0.75 load factor.
- **Graceful Shutdown:** Handles `SIGINT` and `SIGTERM` to flush writes and cleanly release system resources.

---

## Storage Format

Persisted records in `data.flux` use a fixed binary layout with variable-length key and payload fields followed by an integrity checksum:

```
+-------------------+--------------------+----------------------+-----------------------+-------------------+
|  id_len (4 Bytes) |     id (N Bytes)   | payload_len (4 Bytes)|   payload (M Bytes)   | checksum (8 Bytes)|
|    (uint32_t)     |      (char[])      |      (uint32_t)      |      (uint8_t[])      |  (uint64_t xxHash)|
+-------------------+--------------------+----------------------+-----------------------+-------------------+
```

### Binary Record Layout
| Field | Type | Size | Description |
| :--- | :--- | :--- | :--- |
| `id_len` | `uint32_t` | 4 Bytes | Length of the document identifier string |
| `id` | `char[]` | $N$ Bytes | Raw document ID bytes (not null-terminated on disk) |
| `payload_len` | `uint32_t` | 4 Bytes | Length of the payload data in bytes |
| `payload` | `uint8_t[]` | $M$ Bytes | Document payload / serialized data |
| `checksum` | `uint64_t` | 8 Bytes | 64-bit checksum calculated over the payload |

On startup, `cold_tier_recover()` performs a sequential pass over `data.flux`, validating each record's length and checksum before loading index entries into memory.

---

## Wire Protocol Reference

CalderaDB communicates over standard TCP using newline-delimited (`\n`) text commands. Responses follow a prefixed return format (`+` for success, `-` for errors, `$` for values/counts).

| Command | Syntax | Success Response | Error Response | Description |
| :--- | :--- | :--- | :--- | :--- |
| **`PING`** | `PING` | `+PONG` | `-ERR <msg>` | Health check / ping server |
| **`SET`** | `SET <key> <value>` | `+OK` | `-ERR <msg>` | Insert or update document |
| **`CAS`** | `CAS <key> <expected> <value>` | `+OK` | `-MISMATCH` for a missing key or unequal value | Atomically replace an exact value. Expected text is a single token. |
| **`GET`** | `GET <key>` | `+<value>` | `-NOT_FOUND` | Retrieve document value by key |
| **`DEL`** | `DEL <key>` | `+OK` | `-NOT_FOUND` | Remove document from storage |
| **`STATS`** | `STATS` | `+<stats_string>` | `-ERR <msg>` | Retrieve server and tier metrics |

---

## Project Structure

```
CalderaDB/
├── include/calderadb/             # Public & internal headers
│   ├── calderadb.h                # Master include file
│   ├── core/types.h               # Core types (document_t, doc_id_t, etc.)
│   ├── engine/engine.h            # Storage engine & tier coordinator
│   ├── hot/hotTier.h              # Hot tier API & structures
│   ├── cold/coldTier.h            # Cold tier API & persistence
│   ├── eviction/evictionPolicy.h  # LRU/LFU/Sliding window eviction policies
│   ├── network/server.h           # Non-blocking TCP server
│   └── util/hashTable.h           # FNV-1a hash table implementation
├── src/                           # C source implementations
│   ├── coldTier.c                 # Append-only log and recovery logic
│   ├── config.c                   # Configuration loader and defaults
│   ├── hashTable.c                # Hash table with dynamic resizing
│   ├── hotTier.c                  # Concurrent memory store & LRU tracking
│   ├── main.c                     # Entrypoint & CLI parser
│   ├── server.c                   # TCP server accept loop & worker dispatch
│   └── types.c                    # Type constructors & destructors
├── tests/                         # Unit and integration test suites
│   ├── testColdTier.c             # Cold tier durability, recovery & tombstone tests
│   ├── testEngine.c               # Engine coordinator, cold fallback & rwlock tests
│   ├── testEviction.c             # O(1) LRU eviction order & capacity tests
│   ├── testHashTable.c            # Hash table unit tests
│   └── testHotTier.c              # Hot tier concurrency and LRU tests
├── bench/                         # Latency and throughput benchmarks
│   ├── benchLatency.c             # Operation latency benchmarks (p50/p95/p99)
│   └── benchThroughput.c          # Spillover & tiered throughput benchmarks
├── scripts/                       # Helper scripts (benchmarking, profiling)
│   └── runBenchmarks.sh
└── Makefile                       # GNU Make build definition
```

---

## Building

### Requirements
- GCC 4.9+ or Clang (supporting C11 standard)
- GNU Make
- POSIX-compliant operating system (Linux / macOS)
- Standard libraries: `pthread`, `m`

### Build Targets

```bash
# Build the production server binary (bin/calderadb)
make

# Build and run the entire test suite (5 suites)
make test

# Build and execute performance benchmarks
make bench

# Build and test with AddressSanitizer, LeakSanitizer, and UndefinedBehaviorSanitizer
make debug

# Run memory leak and correctness checks under Valgrind
make valgrind

# Remove compiled objects and binaries
make clean
```

---

## Configuration

CalderaDB can be configured via CLI flags, configuration files, or default environment settings.

### Command-Line Arguments
| Option | Default Value | Description |
| :--- | :--- | :--- |
| `--port <port>` | `9090` | TCP port for incoming client connections |
| `--data-dir <path>` | `./calderadb-data` | Filesystem directory for cold tier storage files |
| `--hot-capacity <MB>` | `1024` | Maximum RAM capacity allocated for hot tier (in MB) |
| `--sync-policy <policy>` | `everysec` | Durability policy for cold tier (`always`, `everysec`, `no`) |
| `--config <path>` | — | Path to configuration file |
| `--help, -h` | — | Show command-line help |

### Cold Tier Durability Policies (`--sync-policy`)
Users can configure the fsync policy for disk writes to balance durability and write performance:

| Policy | Behavior | Durability Guarantee | Use Case |
| :--- | :--- | :--- | :--- |
| **`always`** | `fdatasync()` before acknowledging each mutation | Acknowledged mutations are synced to storage | Mission-critical data, financial transactions |
| **`everysec`** *(default)* | Background thread issues `fdatasync()` once per second | Acknowledged mutations since the last successful sync may be lost | Recommended default; optimal performance/safety balance |
| **`no`** | Relies on OS flushes during operation and syncs at clean close | High throughput; uncommitted trailing records pruned during crash recovery | Ephemeral caches, bulk loading, high ingestion workloads |

### Starting the Server

```bash
# Run with default settings (port 9090, 1024MB RAM, everysec sync policy)
./bin/calderadb

# Run with maximum durability (SYNC_ALWAYS)
./bin/calderadb --sync-policy=always

# Run with maximum throughput (SYNC_NO)
./bin/calderadb --port 6380 --data-dir ./data --sync-policy no
```

---

## Operating a single instance

Use an explicitly provisioned directory on persistent local storage with
`--data-dir`. The server listens on IPv4 loopback and admits up to 128
connections. For remote clients, keep the listener on loopback and use an
authenticated, encrypted proxy or tunnel.

Requests are limited to 4095 bytes before LF, including an optional CR.
`PING` checks the listener. Use `READY` for write readiness and `STATS` for
the last successful sync, writable status, physical log bytes and live payload
bytes. Storage failures are logged to standard error.

### Authentication and access

Set `CALDERADB_CLIENT_TOKEN` for data access and `CALDERADB_ADMIN_TOKEN`
for data access plus online maintenance. Send `AUTH <token>` on each new
connection before issuing commands. Setting either variable requires authentication.
With neither variable set, loopback clients can use data commands and online
maintenance is disabled. Use distinct, high-entropy tokens. For remote access,
carry the connection through the encrypted tunnel or proxy described above.

### Binary values, expiration and scans

- `BSET <key> <length>\n` takes exactly that many raw bytes immediately
  after the header. There is no trailing separator. The maximum is 1 MiB.
  The reply is `+OK\r\n` on success. An invalid or unauthorized binary
  header closes the connection.
- `BGET <key>\n` replies with `$<length>\r\n` followed by exactly that many
  raw bytes, or an ordinary error line.
- `EXPIRE <key> <seconds>\n` persists an expiration deadline in the disk log.
  Zero expires immediately. Replacing a key with SET, BSET or successful CAS
  clears its expiration. Expired keys disappear from reads and scans, and
  compaction reclaims their records. A log with expiration records requires
  this version of CalderaDB.
- `SCAN <limit> <prefix-hex> <after-hex>\n` returns keys in byte order.
  Use lowercase hex, `-` for the empty prefix or the initial cursor, and a
  limit of 1–100. The reply starts with `+<count> <more>\r\n`, then one
  hex-encoded key per line. When `more` is 1, pass the last key as
  `after-hex` for the next page. Each page reflects the index when scanned.

### Backup, restore and compaction

Authenticate with the admin token and send `COMPACT` to reclaim space with
the server running. Set `CALDERADB_BACKUP_DIR` to an existing, dedicated
directory and send `BACKUP` to publish a point-in-time `data.flux`. Backup
refuses to overwrite an existing snapshot. Both commands hold the storage
lock while copying, so writes and disk reads can pause. Allow room for a
second copy of the live records.

For offline compaction, stop the server and run
`bin/calderadb --data-dir /path/to/data --compact`. For an offline backup,
copy the stopped server's data directory to backup storage. To verify either
type of backup, restore the copy into a fresh directory, start a separate
instance, and check a known value and a known deletion. Restore on the same
byte order. The index is rebuilt from the log.

### Asynchronous replication and manual promotion

Set `CALDERADB_REPLICA_DIR` on the primary to a dedicated, initially empty
directory on standby storage. To survive loss of the primary host, place the
directory on storage reachable without that host and use a filesystem that
provides shared advisory locks, atomic rename and durable sync. The primary
publishes a full, synced snapshot on startup and repeats five seconds after
each attempt. Snapshot copy time can pause writes, and acknowledged mutations
after the last successful snapshot may be lost. Monitor snapshot age and
the service log for replication failures.

For failover, fence the old primary so clients cannot continue writing to it.
Start the standby with `bin/calderadb --data-dir /path/to/replica --promote`
and the desired authentication settings. Leave `CALDERADB_REPLICA_DIR` unset
for that command. Promotion marks the directory so replica writers refuse to
overwrite it, even after the promoted process stops. Subsequent starts can
omit `--promote`. Redirect clients only after verifying the promoted instance.
To establish another standby, configure a fresh, empty replica directory.

### TCP benchmark

Run `make` followed by `python3 bench/benchTCP.py`. The benchmark uses one
loopback client, 3,000 1 KiB values and a 1 MiB hot tier. These are local
measurements on the development filesystem.

| Policy | Operation | Ops/s | p95 | p99 |
| --- | --- | ---: | ---: | ---: |
| always | SET | 21,365 | 0.063 ms | 0.089 ms |
| always | GET | 23,266 | 0.056 ms | 0.089 ms |
| everysec | SET | 22,821 | 0.055 ms | 0.071 ms |
| everysec | GET | 25,920 | 0.052 ms | 0.084 ms |

Both logs were 3,139,890 bytes. Observed restart was 16.5 ms for `always`
and 16.9 ms for `everysec`.

---


## Testing & Quality Assurance

CalderaDB includes 5 dedicated unit test suites:
- **`testColdTier`**: Append verification, real xxHash64 checksum validation, crash recovery index rebuilding, and disk tombstone persistence across restarts.
- **`testEngine`**: Top-level coordinator CRUD, automatic promotion, cold-tier fallback for oversize documents, and multi-threaded reader concurrency.
- **`testEviction`**: $\mathcal{O}(1)$ LRU doubly-linked list eviction order and memory threshold compliance.
- **`testHashTable`**: Dynamic resizing at 75% load factor, collision chaining, and key removal.
- **`testHotTier`**: Concurrency lock verification and boundary checks.

```bash
# Execute unit tests
make test
make all
python3 tests/testServer.py

# Run tests under AddressSanitizer + LeakSanitizer + UBSan
make debug
```

---

## Roadmap

### ✅ Implemented

| Area | Detail |
| :--- | :--- |
| **Two-tier storage** | Hot (RAM hash table) + Cold (append-only binary log) |
| **Automatic promotion** | Cold $\to$ Hot on cache-miss read |
| **$\mathcal{O}(1)$ LRU eviction** | Intrusive doubly-linked list with head/tail pointers |
| **Cold-tier fallback** | `engine_set` automatically falls back to disk when payload exceeds hot capacity |
| **Crash recovery** | Sequential log scan rebuilds offset index at startup |
| **Persisted tombstones** | Deleted keys write `0xFFFFFFFF` tombstones to prevent resurrection on restart |
| **Cold-tier compaction** | Single-pass atomic rewrite via temp file + `rename` |
| **Checksum integrity** | Real canonical xxHash64 per record, verified on cold read |
| **Concurrent access** | `pthread_rwlock_t` on hot tier and engine layer for parallel readers; atomic metrics |
| **TCP wire protocol** | Newline-delimited text; `PING / GET / SET / DEL / STATS` |
| **Persistent connections** | Keep-alive loop with thread-per-client dispatch |
| **Graceful shutdown** | `SIGINT`/`SIGTERM` flush and clean resource release |
| **Build system** | GNU Make with `test`, `bench`, `debug` (ASan/UBSan/LSan), `valgrind` targets |
| **Unit test suite** | 5 test suites covering cold tier, engine, eviction, hashtable, hot tier |
| **Benchmarks** | `benchLatency` (p50/p95/p99) and `benchThroughput` (spillover hit ratios) |

---

### 🔧 Planned (v1.1 scope)

#### Protocol & Feature Additions
- [x] Paginated `SCAN` prefix command
- [x] Persistent `EXPIRE` with lazy expiration and compaction
- [x] Authenticated `COMPACT` administrative TCP command
- [ ] Configuration file loader (`calderadb.conf`)

#### Advanced Storage & Indexing
- [ ] Sliding-window access frequency tracking
- [ ] Configurable eviction policies (LFU / adaptive ARC)
- [ ] Epoll-based event loop for 10k+ concurrent client connections

---

## License

MIT License. See [LICENSE](LICENSE) for details.