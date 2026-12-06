# CalderaDB

CalderaDB is a C11 key-value store with a TCP text protocol, an in-memory LRU
cache, and a checksummed append-only disk log.

## Quick start

Build with GNU Make and GCC or Clang on Linux.

```sh
make
./bin/calderadb --init
./bin/calderadb --allow-unauthenticated
```

Initialize each new data directory once. By default, the server stores data
in `./calderadb-data` and listens on `127.0.0.1:9090`. Use `--data-dir` and
`--port` to override those defaults. See `./bin/calderadb --help` for options.

From another terminal, try a write and read with netcat.

```sh
printf 'SET greeting hello\nGET greeting\n' | nc 127.0.0.1 9090
```

Text commands end with a newline. Use `SET <key> <value>`, `GET <key>`, and
`DEL <key>` for basic access. For binary values, `BSET <key> <length>\n`
takes exactly that many raw bytes and `BGET <key>\n` returns a length header
followed by the raw value.

## Project structure

| Path | Purpose |
| --- | --- |
| `src/` | Server, storage engine, cache, disk log, and configuration |
| `include/calderadb/` | C API and internal headers |
| `tests/` | C unit tests, TCP integration tests, and publication fault tests |
| `bench/` | C, TCP, and YCSB benchmarks |

## Tests and benchmarks

| Command | What it runs |
| --- | --- |
| `make test` | C unit tests |
| `python3 tests/testServer.py` | TCP integration tests after `make` |
| `python3 tests/testPublication.py` | Linux publication fault tests after `make` |
| `make bench` | C throughput, latency, and concurrency benchmarks |
| `python3 bench/benchTCP.py` | Loopback SET/GET throughput, tail latency, and restart time after `make` |
| `make ycsb-smoke` | Small correctness run against CalderaDB |
| `make ycsb-bench` | YCSB workloads A–C with 100,000 records and 1 and 8 client threads |

YCSB requires a Java 8 JDK and Maven, which downloads YCSB Core 0.17.0
on first use. The benchmark uses single-field 1 KiB records and every-second
log syncing. Use a disk-backed `TMPDIR` to measure storage costs. Raw
reports and settings go to `build/ycsb-results/`.
[YCSB 0.17.0 release](https://github.com/brianfrankcooper/YCSB/releases/tag/0.17.0)

## Binary storage format

`data.flux` starts with the eight ASCII bytes `CALDERA2`. Integer fields use
host byte order. Each record stores these fields in order.

| Field | Size | Contents |
| --- | --- | --- |
| Key length | 4 bytes | Number of key bytes |
| Payload length or type | 4 bytes | Value length or a reserved type |
| Header checksum | 8 bytes | xxHash64 of the first eight record bytes |
| Key | Variable | Raw key bytes |
| Payload | Variable | Raw value bytes or an expiration deadline |
| Record checksum | 8 bytes | xxHash64 of all preceding bytes in the record |

Type `0xFFFFFFFF` deletes a key and carries no payload. Type `0xFFFFFFFE`
sets an expiration with an eight-byte Unix timestamp in seconds. Checksums
use native-endian word loads, so restore on a host with the same byte order.
Startup truncates a final incomplete append and rejects corrupt complete records.

## Operating essentials

- **Authentication.** For regular use, set `CALDERADB_CLIENT_TOKEN` for data
  access or `CALDERADB_ADMIN_TOKEN` for data access and online maintenance.
  Send `AUTH <token>` on every connection. Token-free mode is for local development.
- **Durability.** The default `--sync-policy everysec` can lose writes
  acknowledged since the last successful sync. Use `always` to sync before
  acknowledging each mutation. `no` defers syncing until normal shutdown.
- **Backups.** Set `CALDERADB_BACKUP_DIR` to an existing directory and send
  `BACKUP <name>` as admin. Verify the resulting snapshot with
  `./bin/calderadb --verify-backup <path>` and keep an off-host copy. To restore,
  copy it as `data.flux` into a fresh, service-owned directory, set mode
  `0600`, and check `READY` and known values on a separate instance.
- **Maintenance.** `--compact` reclaims space offline. Compaction and backups
  need space for a second copy of the live data and can pause disk access
  when run online. Back up legacy stores before upgrading them offline with
  `--migrate`.
- **Standby.** `CALDERADB_REPLICA_DIR` publishes asynchronous snapshots
  to a dedicated, initially empty directory. Fence the old primary before
  starting the standby with `--promote`. Writes newer than the last snapshot
  may be lost.

MIT licensed. [License](LICENSE)
