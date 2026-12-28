# HTTP benchmark results: Lyvel vs Laravel PHP-FPM, Octane/FrankenPHP, Go, Rust

Generated: 2026-12-28T12:07:06Z

## Setup and parity controls

- Host: Debian GNU/Linux 13 (trixie); kernel `Linux 6.18.33.2-microsoft-standard-WSL2 x86_64 GNU/Linux`; host CPUs: 12.
- Target limits: every target runs in its own transient `systemd-run --scope` cgroup v2 with `CPUQuota=100%` (1 vCPU), `MemoryMax=4G`, `MemorySwapMax=0`.
- Network: k6 and all targets run in the same WSL2 Debian 13 VM over localhost TCP; one target runs at a time.
- Database: SQLite file on ext4, WAL mode, `synchronous=NORMAL`, `busy_timeout=5000`, schema `items(id INTEGER PRIMARY KEY AUTOINCREMENT, title TEXT NOT NULL, body TEXT NOT NULL, created_at TEXT NOT NULL DEFAULT (datetime('now')))`, reset to the same 1000-row seed snapshot before every scenario.
- Routes: `GET /health` -> 200 `{"status":"ok"}`; `GET /feed?limit=20` -> 200 JSON array of items (max 100); `POST /items` -> 201 with `{id,title,body,created_at}` (title required <=255, body required <=2000) or 422 on validation failure. All benchmark routes are stateless (no sessions/CSRF/rate limiting).
- k6 workloads: mixed = 20% health, 60% feed, 20% items; ramp = linear 1 -> 4000 RPS over 120s (`ramping-arrival-rate`, preAllocatedVUs=300, maxVUs=4000); steady = constant 10,50,100 VUs for 60s; fault = 50 VUs for 60s with 80% fast `GET /feed?limit=20` and 20% `GET /feed?limit=20&delay=150` (150ms sleep inside a DB transaction). Separate 5s GET-only warm-up excluded from all metrics; 30s request timeout; k6 runs outside the target cgroup.
- Software: k6 `k6 v2.4.0 (commit/dd9395906d, go1.26.11, linux/amd64)`; SQLite CLI `3.46.1 2024-08-13 09:16:08 c9c2ab54ba1f5f46360f1b4f35d849cd3f080e6fc2b6c60e91b16c63f69aalt1 (64-bit)`; system PHP `PHP 8.4.29 (cli) (built: Dec 17 2026 07:02:15) (NTS)` (PDO SQLite 3.46.1); Go `go version go1.27.5 linux/amd64`; Rust `rustc 1.100.1 (20ddd0171 2026-11-25)`; FrankenPHP v1.14.2 with embedded PHP 8.6.1 (OPcache on, JIT off, memory_limit 128M).
- Peak error-free RPS = highest average RPS over a 10-second window with zero HTTP failures and zero dropped k6 arrivals. Ramp HTTP 4xx/5xx error % = failed HTTP requests (k6 `http_req_failed`, expected statuses 200/201) / executed HTTP requests * 100. Ramp dropped arrival % = dropped k6 arrivals / (executed HTTP requests + dropped arrivals) * 100. Ramp combined error rate % = (HTTP failures + dropped arrivals) / (executed HTTP requests + dropped arrivals) * 100. Cold start = first launch to first 200 `/health` (first scenario, fresh DB, warm OS file cache after builds). Avg/peak CPU and peak memory are from the target cgroup during the ramp run; peak CPU is the highest utilization over a >=1s window.

## Comparison

Main table: ramp columns and memory/CPU/cold start are from the ramp run; steady-100 VU and fault columns are from their own runs. Raw k6 JSON summaries are in `results/raw/<target>/<scenario>.summary.json`; ramp per-second buckets are in `results/raw/<target>/ramp.series.json`. Peak memory is cgroup `memory.peak`, which includes anonymous memory plus page cache charged to the scope (an RSS/peak-memory proxy, not pure process RSS). The harness also samples per-process /proc/<pid> VmRSS (summed across the cgroup processes) and VmHWM (max) during the run; these are stored as `peak_rss_mb` and `peak_hwm_mb` in the raw resource metrics. Per-scenario resource records also include `memory_peak_mb` (cgroup `memory.peak`), `oom_kill` / `oom_group_kill` from cgroup `memory.events`, and `pid_changes` / `pid_disappearances` / `unique_pids` from the sampled cgroup PID set.

Peak CPU is the highest target-cgroup utilization over a >=1s window; values slightly above 100% (up to ~110%) occur because a 1s window can overlap 11 cgroup quota periods of 100ms. The 1 vCPU quota itself is 100000us per 100000us period and is enforced per period.

| Target | Peak error-free RPS (ramp) | Ramp HTTP 4xx/5xx error % | Ramp dropped arrival % | Ramp p50 (ms) | Ramp p95 (ms) | Ramp p99 (ms) | Steady 100 VU RPS | Steady 100 VU p99 (ms) | Peak memory (cgroup, MB) | Avg CPU % | Peak CPU % | Cold start / wake (s) | Fault p99 (ms) | Fault error % |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| lyvel-aot | 0.00 | 99.64 | 0.00 | 0 | 0 | 0 | 195.19 | 657.72 | 334.27 | 92.26 | 98.76 | 3.678 | 137.42 | 0.00 |

## Ramp detail (1 -> 4,000 RPS)

| Target | First error at target RPS | First error time (s) | First error failed / dropped | Max error-free 10s window RPS | Peak 1s requests | Avg RPS | Total HTTP requests | HTTP error % | Dropped iterations | Ramp wall (s) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| lyvel-aot | 267.6 | 8 | 388/0 | 0.00 | 3973 | 2000.24 | 240030 | 99.64 | 0 | 121.0 |

HTTP failures are not broken down by status code in the saved k6 summaries; target logs are saved per scenario in `results/target-logs/` and under `/opt/bench/work/logs/` during a run.

## Steady concurrency (10 / 50 / 100 VUs, 60s each)

| Target | VUs | RPS | Error % | p50 (ms) | p95 (ms) | p99 (ms) | Avg CPU % | Peak CPU % | Peak memory (MB) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| lyvel-aot | 10 | 201.34 | 0.00 | 48.80 | 79.66 | 93.27 | 89.00 | 100.21 | 928.82 |
| lyvel-aot | 50 | 196.67 | 0.00 | 251.08 | 328.27 | 361.43 | 88.22 | 94.28 | 862.39 |
| lyvel-aot | 100 | 195.19 | 0.00 | 510.64 | 624.47 | 657.72 | 88.19 | 95.31 | 868.66 |

## Mixed-workload fault test (80% fast feed / 20% 150ms delayed feed)

| Target | VUs | RPS | Error % | p50 (ms) | p95 (ms) | p99 (ms) | Avg CPU % | Peak CPU % | Peak memory (MB) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| lyvel-aot | 50 | 509.34 | 0.00 | 95.90 | 113.46 | 137.42 | 99.99 | 100.27 | 1046.74 |

## Parity and configuration differences

- **PHP-FPM has an extra network/proxy hop and process.** PHP-FPM runs behind nginx (PHP-FPM 8.4 + nginx 1.26 both inside the 1 CPU / 4 GiB scope), while Octane/FrankenPHP, Go, Rust and Lyvel answer directly on localhost. nginx CPU/memory usage is charged to the PHP-FPM target.
- **The two PHP variants do not run the same PHP build.** PHP-FPM uses system PHP 8.4.29; Octane uses FrankenPHP v1.14.2 with embedded PHP 8.6.1 and its own ini (OPcache on, JIT off, memory_limit 128M). System PHP-FPM was aligned to OPcache on, JIT off, memory_limit 128M, but the PHP versions and SAPIs differ (FPM SAPI vs FrankenPHP worker SAPI).
- **Different SQLite driver implementations and versions.** PHP uses PDO SQLite 3.46.1; Lyvel loads system libsqlite3 3.46.1 via FFI; Go uses `modernc.org/sqlite` v1.62.0 (pure-Go SQLite translation); Rust uses `rusqlite` 0.43.0 with `libsqlite3-sys` 0.40.0. All use the same file schema, 1000-row seed, WAL, synchronous=NORMAL, busy_timeout=5000, but SQLite engine builds and binding layers differ.
- **Different transaction start modes and sleep behavior affect the delayed fault test.** PHP `DB::transaction`, Rust `db::transaction` and Lyvel use deferred `BEGIN` (read snapshot, sleep, commit). Laravel Go's SQLite driver sets `_txlock=immediate`, so every `db::Transaction`/`TransactionValue` takes a write lock at BEGIN; Go's 150ms delayed reads therefore serialize through SQLite's single-writer lock as well as holding one pooled connection. Rust's `std::thread::sleep` blocks a Tokio worker thread in addition to holding the DB connection; PHP's `usleep` blocks an FPM worker; Go's `time.Sleep` blocks a goroutine only; Lyvel's `time.sleep_ms` blocks its single event-loop thread, stalling all requests for 150ms per delayed request.
- **Concurrency/worker and DB pool models are not identical.** FPM: pm=static, 10 children (one PDO connection per request/worker), plus nginx; Octane: 10 FrankenPHP workers; Go: net/http goroutines with `DB_MAX_CONNECTIONS=10`; Rust: Tokio server with `DB_MAX_CONNECTIONS=10`; Lyvel: single-threaded event loop with one SQLite connection and no pool. All target limits are still the same 1 vCPU / 4 GiB cgroup; the pool/worker setting is 10 where the framework has one.
- **Session/cache parity is stateless.** No benchmark route uses sessions, cookies, CSRF or cache writes on any target. PHP sets SESSION_DRIVER=array, CACHE_STORE=array, QUEUE_CONNECTION=sync; Go sets SESSION_DRIVER=memory, CACHE_STORE=memory, QUEUE_CONNECTION=sync; Rust keeps the skeleton's database cache/session config but API routes have no session middleware and do not touch those tables; Lyvel's benchmark routes bypass the kernel/session layer entirely (as the `/ping` baseline did).
- **Lyvel route depth differs from the Laravel targets.** Lyvel handles `/health`, `/feed`, `/items` directly in its event loop before the kernel/router (hand-building JSON and using `std.sqlite` FFI), while Laravel PHP/Octane/Go/Rust go through their framework router, controller/handler and validation layers. Invalid-limit handling also differs slightly: PHP, Go and Lyvel return 422 for a bad `limit`, Rust's `#[laravel::query]` struct falls back to the default of 20. Load tests always send `limit=20`.
- **Cold start is defined differently per runtime.** `lyvel-vm` is started with `lymar run --no-cache`, so its cold start includes JIT compilation plus Lyvel boot/migrate/seed on every restart. `lyvel-aot` is a precompiled `-O2` binary built before the run and launched directly, so its cold start is only process start plus Lyvel boot/migrate/seed. Go and Rust are prebuilt release binaries; PHP-FPM cold start includes php-fpm + nginx start and first-request bootstrap; Octane includes `artisan octane:start` + FrankenPHP startup. All cold starts are measured on the first scenario launch after builds, with a warm OS file cache.
- **Ramp and workload parameters were chosen for this run.** The ramp is a 120-second linear 1 -> 4,000 RPS ramp, shorter than the 20-minute ramp framing used by Laravel's benchmark, so threshold resolution is ~17 RPS/s. The ramp/steady mixed workload (20% health / 60% feed / 20% items) and fault load (50 VUs) were chosen here because the request did not prescribe them. k6 runs outside the target cgroup on the same 12-core WSL2 VM and is not CPU-limited; WSL2 itself is a VM shared with the Windows host. The seeded DB is reset before every scenario but grows with writes during a scenario (only `POST /items` writes).
- **No single overall winner can be declared under these differences.** PHP-FPM pays for nginx and runs PHP 8.4 vs FrankenPHP's embedded PHP 8.6; different SQLite drivers and transaction modes affect the write mix and fault test; `lyvel-vm`'s cold start includes JIT compilation and its server is single-threaded. Comparisons of the direct compiled/worker servers are closer, while PHP-FPM vs Octane and the fault-test numbers must be read with the caveats above.

## Reproduce

```bash
# Inside WSL Debian 13 (root), from the repository:
cd benchmarks/http
make seed
make smoke        # short 5s steady-10 check of all targets, results in /tmp/bench-smoke
make run          # full run: targets x (ramp + steady 10/50/100 + fault)
make report       # regenerate results/RESULTS.md from results/metrics.json
```

See `README.md` for target setup/build steps and environment variables (`TARGETS`, `SCENARIOS`, `RAMP_SECONDS`, `STEADY_DURATION`, `FAULT_VUS`, ...).
