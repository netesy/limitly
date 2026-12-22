# Lyvel / Zuma — gap analysis

This document lists only areas where Lyvel and Zuma still lag. It is not a
feature catalog. Gaps are framed for Lymar-native design — typed frames,
traits, enums dispatched with `match`, staged compile-time work, fallible
types, and no runtime magic — not as a checklist of the frameworks we take
inspiration from. Where a feature is missing entirely, it says No. Where a
smaller version exists, it says Partial and explains the remaining gap.

(Lycan has no remaining tracked gaps.)

---

## 1. Lyvel — remaining gaps

### 1.1 Core architecture

| Area | Status | Remaining gap |
|---|---|---|
| Service container | Partial | Basic `Container` (bind/singleton/instance/make) exists and is populated in bootstrap; bindings are string keys to `any` factories — no typed resolution, compile-time wiring, or container events. |
| Service providers | No | Composition root is a hard-coded `bootstrap/app.lm`; no `ServiceProvider` trait with `register`/`boot` lifecycle or deferred providers. |
| Configuration | Partial | Single env-driven `AppConfig`; config is read at runtime — no staged/compile-time config tree or per-environment typed config frames. |
| Middleware | Partial | Typed `Middleware` frames (before/after) run through `Pipeline` for the global stack; per-route `with_middleware`/group specs are dispatched by the kernel with `name:param` params, named groups, and priority ordering but still as runtime string lists resolved to fn-closures; no terminate(). |
| CSRF protection | Partial | Token generation/validation is inline kernel logic, not a `Middleware` frame implementation. |
| Exception handling | No | Error pages exist (`ErrorPages`); no exception-renderer trait, reportable-error types, or logging hooks. |
| Logging | Partial | Single sink with four levels; needs driver frames behind a trait (file/stdout) and an enum level set instead of ad-hoc strings. |

### 1.2 Routing and HTTP

| Area | Status | Remaining gap |
|---|---|---|
| Route model binding | Partial | Routes map string names to handlers; no declared model bindings (typed route params resolved to rows) — would fit a staged route table. |
| Request | Partial | No raw-body/streaming accessors on `Request`. |
| Rate limiting | Partial | `RateLimiter` + global `ThrottleMiddleware` only; limits can't be declared per-route/per-group on the route itself, and the window is fixed (no sliding window). |
| HTTP/2/3 and WebSocket | Partial | `std.wss` has no TLS termination; `WebSocketServer` is a single-handler frame — no typed path routing, channel/room auth, keepalive, or typed event/queue-to-socket bridge. |

### 1.3 Database and ORM

| Area | Status | Remaining gap |
|---|---|---|
| Database drivers | Partial | SQLite snapshot persistence exists (whole-store JSON mirror hydrated on boot); the query engine stays in-memory — a real driver would be an FFI-backed driver frame behind a `DatabaseDriver` trait executing actual SQL; no MySQL/PostgreSQL/SQL Server. |
| Migrations | Partial | Batching, indexes, FK declarations, FK/unique enforcement, and DDL export (`table_ddl`) exist; `Blueprint` emits DDL strings that nothing executes — migrations should run through the driver trait. |
| Query builder | Partial | No join/having/subquery/union/chunk/upsert builders on `QueryBuilder`. |
| Models | Partial | Rows are untyped `{str: str}` dicts; no typed model frames with property casting, accessors/mutators, hidden/appends, mass-assignment protection, or lifecycle hooks. |
| Relationships | Partial | Eager loading covers has_many/belongs_to plus morph_to/morph_many/belongs_to_many (pivot); relations aren't declared on typed model frames, and there's no lazy loading or typed query-constraint API on relation lookups. |
| Transactions/locking | Partial | Snapshot-based nested transactions plus cooperative row-level locks (`lock_row`/`lock_query`, shared/exclusive, released on commit/rollback); in-process only — no driver-level `SELECT FOR UPDATE` or deadlock detection. |
| Soft deletes | Partial | `with_trashed`/`only_trashed`/`without_trashed` are per-query opt-ins; no typed global-scope mechanism or model lifecycle hooks around delete/restore. |

### 1.4 Authentication, authorization, and security

| Area | Status | Remaining gap |
|---|---|---|
| Guards/providers | Partial | `AuthGuard` keeps credentials in memory; no provider frames backed by the users table, and policies are a separate map rather than declared on models/resources. |
| Password hashing | Partial | Only iterated HMAC-SHA256 (`s2$`) and legacy `pwd$v1$`; no memory-hard KDF (argon2id/bcrypt) — would need FFI or a `std.crypto` addition. |
| Session drivers | Partial | Memory + file drivers exist; no database/redis persistence, drivers aren't behind a trait, and cookie encryption is opt-in rather than default. |
| Auth surfaces | Partial | Registration/profile/MFA/passkeys/SSO exist in the framework but aren't exposed as typed Zuma resources/pages. |

### 1.5 Caching, queues, events, mail, storage, scheduling

| Area | Status | Remaining gap |
|---|---|---|
| Cache | Partial | Tags and file persistence exist on the concrete `CacheStore`; no atomic lock API and no driver trait for database/redis backends. |
| Queue | Partial | Durable `FileQueue` + `queue:work --file` exist; jobs are name+payload strings dispatched to fn handlers — no typed `Job` frames, delays, chains, job middleware, or scheduled dispatch; `work_batch_parallel` still falls back to sequential `work_all`. |
| Events/listeners | Partial | Synchronous name+string dispatcher; no typed event frames, listener traits, queued listeners, discovery, model lifecycle events, or broadcasting. |
| Scheduler | Partial | `schedule:run` executes due tasks once; no daemon loop command and no sub-minute `ScheduledTask` kinds. |
| Mail | Partial | Real SMTP/smtps transport exists; `Mailable` is already a frame but has no attachment parts, view-based templates, or API transports; queued `SendMailJob` writes to the mail log only. |
| Notifications | Partial | No `Notification` frame with channel drivers (mail/database) or queued delivery. |
| File storage | Partial | Local-disk `Storage` frame only; no driver trait for S3/FTP, no disk roots/symlinks, no `/storage` serving route. |

### 1.6 Console, testing, and ecosystem

| Area | Status | Remaining gap |
|---|---|---|
| Artisan CLI | Partial | Commands parse args via ad-hoc string matching; no typed option/argument parser or interactive prompt helpers. |
| Test helpers | Partial | `TestCase` provides an HTTP client (get/post/put/delete) plus status/body/database assertions; no test doubles behind traits (fake DB/cache/queue/mail), no database-refresh trait, no browser kit. |
| Packages/ecosystem | Partial | PluginManager discover→register→boot lifecycle + PluginHost exist; plugins are convention-based — no staged plugin manifests or typed extension points (routes, migrations, panel resources, field types). |

---

## 2. Zuma — remaining gaps

Rendering boundary: all table, form, infolist, and widget rendering lives in
`src/framework/lycan/render.lm`. The admin engine (Zuma) owns configuration,
panel settings, and serves at `/admin` (resources at `/admin/<slug>`).

### 2.1 Table

| Area | Status | Remaining gap |
|---|---|---|
| Table features | Partial | Drag-and-drop column reordering works (HTML5 DnD in the Columns panel → `set_order` table action); column order/visibility persist per actor in the `zuma_table_prefs` table (`_save_table_prefs` on every table action, applied as mount overrides in `page()`/`nested_page()`); prefs cover only order/hidden — sort, filters, and per-page are not persisted. |
| Filters | Partial | Query-builder kinds exist (text/number/date/date_range/boolean) with operator selects (`fo_<key>` state, incl. empty/not-empty ops), select/ternary/relationship filters, and an `fmode` all/any toggle for flat AND/OR grouping; no typed `FilterGroup` tree for nested conditions. |
| Actions | Partial | CSV export and CSV import exist (upload or paste, header→field mapping by key/label, per-row validation, password hashing, tenant stamping, `preview=1` dry-run); files over 100 data rows import in session-resumed chunks (`IMPORT_CHUNK`, `resume=1` + `offset` continue form, cumulative totals); the upload text is still held whole in memory/session — no true streaming parse. |

### 2.2 Relations

| Area | Status | Remaining gap |
|---|---|---|
| Relation resolution | Partial | `relations()` declares typed `ResourceRelation`s — belongs_to/has_one/has_many plus `morph_to` (`<key>_type`/`<key>_id`, resolves registry slug or backing `table_name()`) and `belongs_to_many` (`pivot_table` optional — falls back to the conventional alphabetical `<a>_<b>` name, `owner_key_is`); `constrained`/`constrained_op` add eq/ne/gt/gte/lt/lte/null/not_null filters to related lookups; dotted paths expand collections at every hop through real table queries with `slug:key` overrides; resolution is lazy with per-render memoization (`_rel_rows_lookup_c` cache shared across a table render) — there is no eager/batch-fetch API and morph types are registry slugs rather than arbitrary class names. |

### 2.3 Dashboard and custom pages

| Area | Status | Remaining gap |
|---|---|---|
| Dashboard | Partial | `Widget` renders stat cards and Chart.js charts (`chart_doughnut`/`chart_bar`/`chart_line` → `chart_labels`/`chart_values` serialized into a `data-zuma-chart` canvas config, initialized by zuma.js with Chart.js from CDN); widget data is hand-computed in `seed()` — no typed aggregate-query API over resources. |
| Custom pages | Partial | `CustomPage` supports typed composition — `PageSection` frames (`Text`/`Html`/`Widgets`/`Table` kinds via `page_section_*` builders, widget grids with column override, live lycan-mounted resource tables) rendered by `_render_page_sections` alongside `view`/`html`/`subnav`; section data is declared statically at registration — no reactive bindings or per-request query API. |

### 2.4 Extensibility

| Area | Status | Remaining gap |
|---|---|---|
| Plugin system | Partial | Discover→register→boot lifecycle is wired in bootstrap via PluginManager; cross-module function reference typing limitation tracked in bugs.md. |
