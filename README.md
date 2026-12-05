# CalderaDB

CalderaDB is a tiered NoSQL key-value store written in C11. It records
mutations in an append-only disk log and caches recently used documents in
memory. The cache uses least-recently-used (LRU) eviction.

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
|         (poll listener, one worker per connection)       |
+-------------------------------------------------------------+
                              |
                              v
+-------------------------------------------------------------+
|                       Storage Engine                        |
|            (Tier Coordinator, Promotion & Eviction)         |
+-------------------------------------------------------------+
            |                                     |
            v (Hot Hits / Writes)                 v (Cold Reads / Log Writes)
+------------------------+           +------------------------+
|        Hot Tier        |           |       Cold Tier        |
|  (In-Memory Hash Table |           |  (Append-Only Log:     |
|   pthread_rwlock, LRU) |           |   data.flux + xxHash)  |
+------------------------+           +------------------------+
```

### Component Details
1. **TCP Server** polls the loopback listener and dispatches each accepted connection to a dedicated thread, up to 128 active connections.
2. **Storage Engine** writes mutations to the disk log and caches documents that fit. Reads that miss the cache can promote documents from disk. Documents with expiration deadlines stay on disk.
3. **Hot Tier** uses a chained FNV-1a hash table protected by a read/write lock. The table attempts to double before an insertion when the load factor is at least 75%. A mutex protects the LRU list, which supports constant-time unlinking and moving entries to the front.
4. **Cold Tier** stores records in `data.flux` and maintains an in-memory offset index. A chain of updates or deletions can be compacted into a new log containing the live records.

---

## Storage Format

The v2 log starts with the eight bytes `CALDERA2`. Integer fields use the host byte order. Each record then contains the following fields in order.

| Field | Size | Description |
| :--- | :--- | :--- |
| Key length | 4 bytes | Length of the key |
| Payload length or type | 4 bytes | Value length or a reserved record type |
| Header checksum | 8 bytes | xxHash64 of the two length fields |
| Key | Variable | Raw key bytes |
| Payload | Variable | Value or expiration deadline |
| Record checksum | 8 bytes | xxHash64 of the preceding record bytes, including the header and key |

A delete uses type `0xFFFFFFFF` and has no payload. An expiration record uses type `0xFFFFFFFE` and has an eight-byte Unix deadline in seconds. Both have a record checksum. Checksums use native-endian word loads.

During startup, recovery verifies each complete header before using its lengths. A final short header or a validated header followed by a short body is treated as an interrupted append and truncated. If any complete header or record fails validation, startup stops and leaves the log intact.

To upgrade a legacy log, stop the old server, take an offline copy, and run `./bin/calderadb --data-dir /path/to/data --migrate` with the new binary. Migration takes the store lock, verifies the legacy checksums, and atomically replaces the log with a compacted v2 copy. It preserves live values and their expiration deadlines. It refuses to modify a legacy log with a detectable checksum error or incomplete record. Legacy checksums cover payload bytes only, so check the offline copy against a known-good backup if you suspect key or metadata corruption. For an empty legacy store, initialize a fresh directory. Older binaries cannot read v2. After upgrading a primary, wait for it to publish a v2 snapshot before promoting its standby.

---

## Wire Protocol Reference

CalderaDB accepts LF or CRLF command lines over TCP. Reply lines end in CRLF. Success replies start with `+`, errors with `-`, and binary value headers with `$`.

| Command | Syntax | Success Response | Error Response | Description |
| :--- | :--- | :--- | :--- | :--- |
| **`PING`** | `PING` | `+PONG` | `-ERR <msg>` | Check that the server responds |
| **`SET`** | `SET <key> <value>` | `+OK` | `-ERR <msg>` | Insert or update document |
| **`CAS`** | `CAS <key> <expected> <value>` | `+OK` | `-MISMATCH` for a missing key or unequal value, or `-ERR <msg>` | Atomically replace an exact value. The expected field ends at the next space and can be empty. |
| **`GET`** | `GET <key>` | `+<value>` | `-NOT_FOUND` or `-ERR <msg>` | Retrieve a text value. Use `BGET` for values containing NUL, LF or CR, or exceeding 8190 bytes. |
| **`DEL`** | `DEL <key>` | `+OK` | `-NOT_FOUND` or `-ERR <msg>` | Remove document from storage |
| **`STATS`** | `STATS` | `+<stats_string>` | `-ERR <msg>` | Retrieve engine and tier metrics |
| **`READY`** | `READY` | `+READY` | `-ERR storage unhealthy` | Check whether the cold tier reports itself writable |

---

## Project Structure

```
CalderaDB/
├── include/calderadb/             # Public & internal headers
│   ├── calderadb.h                # Master include file
│   ├── config.h                   # Configuration API
│   ├── core/types.h               # Core types (document_t, doc_id_t, etc.)
│   ├── engine/engine.h            # Storage engine & tier coordinator
│   ├── hot/hotTier.h              # Hot tier API & structures
│   ├── cold/coldTier.h            # Cold tier API & persistence
│   ├── eviction/evictionPolicy.h  # Eviction policy type definitions
│   ├── network/server.h           # TCP server API
│   └── util/hashTable.h           # FNV-1a hash table implementation
├── src/                           # C source implementations
│   ├── coldTier.c                 # Append-only log and recovery logic
│   ├── config.c                   # Configuration loader and defaults
│   ├── engine.c                   # Storage engine and tier coordination
│   ├── hashTable.c                # Hash table with dynamic resizing
│   ├── hotTier.c                  # Concurrent memory store & LRU tracking
│   ├── main.c                     # Entrypoint & CLI parser
│   ├── server.c                   # TCP server accept loop & worker dispatch
│   └── types.c                    # Type constructors & destructors
├── tests/                         # Unit and integration test suites
│   ├── testColdTier.c             # Cold tier durability, recovery & tombstone tests
│   ├── testEngine.c               # Engine CRUD, cold reads and concurrent readers
│   ├── testEviction.c             # O(1) LRU eviction order & capacity tests
│   ├── testHashTable.c            # Hash table unit tests
│   ├── testHotTier.c              # Hot tier insertion and lookup tests
│   └── testServer.py              # TCP integration tests
├── bench/                         # Latency and throughput benchmarks
│   ├── benchConcurrency.c        # Concurrent access benchmark
│   ├── benchTCP.py                # Loopback TCP benchmark
│   ├── benchLatency.c             # Operation latency benchmarks (p50/p95/p99)
│   └── benchThroughput.c          # Spillover & tiered throughput benchmarks
└── Makefile                       # GNU Make build definition
```

---

## Building

### Requirements
- A C11 compiler with GNU extensions (GCC by default or Clang via `make CC=clang`)
- GNU Make
- Linux is covered by CI. The source also has a macOS disk-sync path.
- POSIX threads and the math library (`-lpthread -lm`)
- Python 3 for the TCP integration tests and benchmark, and Valgrind for `make valgrind`

### Build Targets

```bash
# Build the server binary (bin/calderadb)
make

# Build and run the five C test suites
make test

# Build and run the C benchmarks
make bench

# Rebuild and run the C tests and benchmarks with ASan and UBSan
make debug

# Run the C test binaries under Valgrind
make test
make valgrind

# Remove compiled objects and binaries
make clean
```

---

## Configuration

CalderaDB starts with built-in defaults. Command-line options and settings loaded via `--config` are applied in argument order. Environment variables configure authentication, backups, and replication.

### Command-Line Arguments
| Option | Default Value | Description |
| :--- | :--- | :--- |
| `--port <port>` | `9090` | TCP port for incoming client connections |
| `--data-dir <path>` | `./calderadb-data` | Filesystem directory for cold tier storage files |
| `--hot-capacity <MiB>` | `1024` | Hot cache budget for documents, copied keys, and hash entries |
| `--disk-budget <MiB>` | `65536` | Budget for the active log and its compaction copy |
| `--index-budget <MiB>` | `128` | Cold-index memory budget |
| `--max-record-size <MiB>` | `1` | Maximum value size accepted from the disk log |
| `--max-connections <count>` | `128` | Limit on active TCP workers, from 1 to 128 |
| `--sync-policy <policy>` | `everysec` | Durability policy for cold tier (`always`, `everysec`, `no`) |
| `--config <path>` | — | Path to configuration file |
| `--compact` | — | Compact an existing log offline and exit |
| `--init` | — | Initialize a new store and exit |
| `--migrate` | — | Upgrade an offline legacy log to v2 and exit |
| `--promote` | — | Promote a standby snapshot and start serving |
| `--allow-unauthenticated` | — | Allow token-free loopback access for local development |
| `--help, -h` | — | Show command-line help |

### Configuration Files

Configuration files accept `key=value` lines for `port`, `data_dir`,
`hot_capacity_mb`, `disk_budget_mb`, `index_budget_mb`, `max_record_mb`,
`max_connections`, and `sync_policy`. The memory and disk settings use MiB.
The config file also accepts the timeout settings listed below.

Whitespace around the key and value is trimmed. Empty lines and lines whose
first non-whitespace character is `#` are ignored. Unknown keys and malformed
settings fail startup with the filename and line number.

### Cold Tier Durability Policies (`--sync-policy`)

| Policy | Sync behavior |
| :--- | :--- |
| **`always`** | Syncs the log before acknowledging each mutation. |
| **`everysec`** (default) | A background thread waits one second between sync attempts. Acknowledged mutations since the last successful sync may be lost in a crash. |
| **`no`** | Skips per-mutation and background syncs. Normal shutdown attempts to sync the log. Acknowledged mutations may be lost in a crash. |

Log sync uses `fdatasync()` on Linux and `F_FULLFSYNC` on macOS.

### Starting the Server

```bash
# Initialize a new store once
./bin/calderadb --init

# Run locally for development without a token
./bin/calderadb --allow-unauthenticated

# Run with the configured environment token and sync each mutation before acknowledging it
./bin/calderadb --sync-policy=always

# Initialize a separate store and run it without periodic or per-mutation syncs
./bin/calderadb --data-dir ./data --init
./bin/calderadb --port 6380 --data-dir ./data --sync-policy no --allow-unauthenticated
```

---

## Operating a single instance

On normal shutdown, `SIGINT` and `SIGTERM` stop the listener, drain the
connection workers, and sync the log. If the final sync or log close fails,
CalderaDB logs the error and exits with status 1.

Use an explicitly provisioned directory on persistent local storage with
`--data-dir`. Run `--init` once after mounting the volume. Normal startup and
offline compaction require an existing v2 log. For a restore, place the backup
log in the destination directory before starting the server. The server listens
on IPv4 loopback and admits up to the configured connection limit. For remote
clients, keep the listener on loopback and use an
authenticated, encrypted proxy or tunnel.

The service user must own the data, backup, and replica directories, and only
that user may have write permission. CalderaDB creates owner-only data and
lock files and rejects existing files that grant group or other access. Before
upgrading or restoring, verify ownership and set the existing `data.flux`,
`index.flux`, and any role or identity files to mode `0600`. Use a service-owned
directory with trusted parent paths, including on shared replica storage.

Command lines are limited to 4095 bytes before LF, including any CR.
`SCAN` lines allow up to 262175 bytes before LF.
`PING` checks the listener. Use `READY` for write readiness and `STATS` for
writable status, physical log bytes, and indexed payload bytes. Indexed bytes
can include expired records until compaction. The `last_sync` timestamp starts
at open time and is updated during syncing or compaction. Storage I/O failures
such as append and background sync errors are logged to standard error.

### Capacity limits and recovery

Before each mutation, CalderaDB checks that the active log, pending append,
and projected compacted log fit the disk budget. It also checks available
filesystem space for the append and compaction copy, plus 4 MiB of headroom.
When old or expired records can make room, it compacts and retries once before
returning `-ERR disk capacity reached`. This is an admission check. Use a
dedicated volume or external quota to isolate the store from other writers.
Snapshots on the same filesystem also leave space for the primary's compaction
copy. Automatic compaction temporarily holds the storage lock.

Capacity rejections leave reads and storage health available. If writes keep
failing, check `log_bytes`, available space, and the configured budget. Free
space or use a larger volume and run offline `--compact`. If there is no room
for the copy, stop the server, copy the log to a larger service-owned directory,
and compact and verify it there before switching paths. When an actual I/O
failure marks the tier unhealthy, restart after resolving it.

The cold-index limit accounts for entries, copied keys, and bucket allocations,
including bucket growth during recovery. At its limit, new keys return
`-ERR index capacity reached`. Updates and deletes of existing keys can still
proceed if disk space allows. Expired keys can be reclaimed by compaction.
`STATS` reports estimated cold-index usage as `index_bytes`. If replay exceeds
the configured index budget, startup fails without discarding the log. Raise
the budget for an offline compaction and retry startup with the desired limit.
The daemon defaults to a 1 MiB stored value limit. Raise `--max-record-size` if
an existing store created through the C API contains larger values. The binary
wire limit remains 1 MiB.

The TCP server holds at most 16 MiB of binary upload frames across all
connections. A client gets `-ERR upload capacity reached` and is disconnected
when its frame would exceed that budget. Tune the worker limit to budget for
connection stacks, response buffers, and in-progress requests. The storage and
worker limits bound the tracked allocations. Total process memory also includes
allocator overhead, hot bucket arrays, and the operating system's thread stacks.

### Authentication and access

Set `CALDERADB_CLIENT_TOKEN` for data access and `CALDERADB_ADMIN_TOKEN`
for data access plus online maintenance. Send `AUTH <token>` on each new
connection before issuing commands, including `PING` and `READY`. The server
requires at least one token to start. For local development, set neither
variable and pass `--allow-unauthenticated` to allow data commands on loopback.
Online maintenance still requires an admin token. Offline initialization,
migration and compaction do not need a token. When configuring both tokens,
use distinct, high-entropy values.

### Connection timeouts

| Config key | Default | Time measured |
| :--- | :--- | :--- |
| `auth_timeout_ms` | `5000` | From accepting a connection until successful authentication |
| `frame_timeout_ms` | `10000` | From processing the first byte of a request through its complete line and any binary body |
| `idle_timeout_ms` | `60000` | Waiting for the first byte of the next request, including the first request after connect |
| `reply_timeout_ms` | `5000` | From when a reply is ready until it has been sent |

Timeouts are positive milliseconds. Failed authentication and partial socket
progress leave the current deadline in place. A timeout closes the connection.
Reply timing covers the socket write, while storage operations still use their
normal execution path. When all workers are occupied, the server attempts a
nonblocking `-ERR server busy` reply before closing the new connection.

### Binary values, expiration and scans

- `BSET <key> <length>\n` takes exactly that many raw bytes immediately
  after the header. There is no trailing separator. The maximum is 1 MiB.
  The reply is `+OK\r\n` on success. A rejected or unauthorized `BSET`
  header closes the connection, including overlong headers and headers
  containing NUL. Reconnect before sending another command.
- `BGET <key>\n` replies with `$<length>\r\n` followed by exactly that many
  raw bytes, or an ordinary error line.
- `EXPIRE <key> <seconds>\n` persists an expiration deadline in the disk log.
  Zero expires immediately. Replacing a key with SET, BSET or successful CAS
  clears its expiration. Expired keys disappear from reads and scans, and
  compaction reclaims their records. Open logs containing expiration records with
  a build that supports that record type.
- `SCAN <limit> <prefix-hex> <after-hex>\n` returns keys in byte order.
  Use lowercase hex, `-` for the empty prefix or the initial cursor, and a
  limit of 1–100. The reply starts with `+<count> <more>\r\n`, then one
  hex-encoded key per line. When `more` is 1, pass the last key as
  `after-hex` for the next page. Each page reflects the index when scanned.

### Backup, restore and compaction

Authenticate with the admin token and send `COMPACT` to reclaim space with
the server running. Set `CALDERADB_BACKUP_DIR` to an existing, dedicated
directory and send `BACKUP <name>` to publish a point-in-time `<name>.flux`
file. Names are 1–64 ASCII letters, digits, hyphens, or underscores. The
names `data` and `index` are reserved. The
unnamed `BACKUP` command still writes `data.flux`. Backups refuse to overwrite
an existing snapshot or publish to a standby or promoted store. Both backup
and compaction hold the storage lock while copying, so writes and disk reads
can pause. Allow room for a second copy of the live records.

For offline compaction, stop the server and run
`bin/calderadb --data-dir /path/to/data --compact`. For an offline backup,
copy `data.flux` from the stopped server to backup storage.

#### Scheduled copies and retention

1. Generate a unique UTC name for each run, such as `20261205T221500Z-daily`.
   Connect to the instance, authenticate with its admin token, send
   `BACKUP 20261205T221500Z-daily`, and require a `+OK` reply before treating
   that run as successful.
2. Verify the snapshot with
   `bin/calderadb --verify-backup /path/to/backups/20261205T221500Z-daily.flux`.
   Verification opens the file read-only, checks the header and every record,
   and rejects incomplete or corrupted snapshots. Supply larger index or
   record limits if that store requires them.
3. Transfer the snapshot and its SHA-256 digest to protected storage reachable
   after loss of the primary host. Stage the transfer under a temporary name,
   compare the destination digest against the source, then publish the final
   name. Keep the snapshot owner-only and record the time the copy was verified.
4. Apply retention only to completed, verified copies after a newer copy has
   been verified. Choose a policy that meets your recovery requirements. A
   starting point is seven daily and four weekly copies.

If publication returns an error or the connection closes before the reply,
the named file may already be visible. Retry with a new name. A file with a
temporary suffix such as `.flux.XXXXXX` is a staging artifact.
Remove abandoned staging files only after confirming the publisher has stopped.

#### Timed restore drill

1. Start a timer before retrieving a verified off-host snapshot. Create a fresh
   directory owned by the service user, copy the snapshot to `data.flux` with
   mode `0600`, and verify it again. Use a host with the same byte order.
2. Start a separate instance pointed at that directory on an unused loopback
   port, with credentials for the drill and the backup and replica destinations
   unset. The server rebuilds its index from the snapshot.
3. Authenticate and require `READY`. Check a known live value, a known deletion,
   and expiration behavior if the workload uses it. Record the snapshot age
   and the elapsed time until those checks pass. Shut down the drill instance.

### Asynchronous replication and manual promotion

Set `CALDERADB_REPLICA_DIR` on the primary to a dedicated, existing,
initially empty directory on standby storage. To survive loss of the primary host, place the
directory on storage reachable without that host and use a filesystem that
provides shared advisory locks, atomic rename and durable sync. The primary
publishes a full, synced snapshot on startup and repeats five seconds after
each attempt. Snapshot copy time can pause writes, and acknowledged mutations
after the last successful snapshot may be lost. Monitor snapshot age and
the service log for replication failures.

On the first publish, CalderaDB records the primary's persistent `source.id`
in the standby marker. Every publish checks that identity under the destination
lock. Keep `source.id` with that primary across restarts. When cloning or
restoring into a new primary, copy only `data.flux` and use a fresh standby
directory. A legacy standby marker has no binding. Stop older publishers
before upgrading and seed a fresh directory, keeping the previous snapshot
until the replacement has been verified.

For failover, fence the old primary so clients cannot continue writing to it.
Start the standby with `bin/calderadb --data-dir /path/to/replica --promote`
and the desired authentication settings. Leave `CALDERADB_REPLICA_DIR` unset
for that command. Promotion marks the directory so replica writers refuse to
overwrite it, even after the promoted process stops. Subsequent starts can
omit `--promote`. Redirect clients only after verifying the promoted instance.
To establish another standby, configure a fresh, empty replica directory.

### TCP benchmark

Run `make` followed by `python3 bench/benchTCP.py`. The benchmark uses one
loopback client at a time, 3,000 values of 1 KiB each, and a 1 MiB hot-tier
budget. It reports SET and GET throughput, p95 and p99 latency, restart time
to the first successful connection, and log size for `always` and
`everysec`.

---

## Testing & Quality Assurance

CalderaDB includes 5 dedicated unit test suites:
- **`testColdTier`**: Append verification, checksum validation, crash recovery index rebuilding, and disk tombstone persistence across restarts.
- **`testEngine`**: Coordinator CRUD, disk reads for oversized documents, and concurrent readers.
- **`testEviction`**: LRU eviction order and the capacity limit.
- **`testHashTable`**: Insertion, lookup, and key removal.
- **`testHotTier`**: Insertion, lookup, and document counts.

```bash
# Execute the C unit tests and Python TCP integration tests
make all test
python3 tests/testServer.py
python3 tests/testPublication.py

# Run C tests and benchmarks under ASan and UBSan
make debug
```

The Linux publication suite stops real test processes immediately before and
after file sync, publication, and directory sync. It checks which generation
can reopen, whether acknowledged writes and deletions survive, and whether
retries preserve existing snapshots. It also injects a directory sync error.

---

## Roadmap

Ideas for future development include sliding-window access frequency
tracking, LFU or ARC eviction, and an event-driven server for higher
connection counts.

---

## License

MIT License. See [LICENSE](LICENSE) for details.
