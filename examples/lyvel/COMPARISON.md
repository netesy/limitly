# Lyvel framework comparison: missing and partial features

This document lists only missing or partial features when comparing:

1. **Zuma** (Lyvel's admin panel engine, `src/framework/zuma`) with **Filament PHP 4** (`filament/filament` 4.x).
2. **Lyvel** (`examples/lyvel`) with **Laravel 12**.
3. **The Lycan component system** and the **non-reactive component system**.

Status values used in the tables:

- **Partial** — a smaller version exists, or only part of the feature exists.
- **No** — not implemented.

---

## 1. Component system gaps

### 1.1 Reactive components — limits and missing features

- Snapshots use **FNV-1a**, not an HMAC or cryptographic signature.
- State values are strings only (`{str: str}`); nested arrays/objects are not first-class.
- `lycan:poll` always polls every 5000 ms; interval suffixes are not parsed.
- No debounce for `lycan:model.live`, no loading/disabled state, no component lifecycle hooks.
- Uploads have no size/type validation and are stored as text.
- Components are registered in code, not discovered from a directory or class annotations.

### 1.2 Non-reactive components — partial / missing

**Partial:** `@component("name", ...) ... @endcomponent` supports props, one default `slot`, and named slots (`@slot("name") ... @endslot`). Components render once without a snapshot or client runtime.

**Missing:**

- Class-based components and auto-discovery.
- Dedicated component unit-test helpers.

---

## 2. Zuma vs Filament PHP 4 gaps

Zuma is a small, compile-time-checked admin resource engine built on Lyvel + Lycan.
Filament 4 is a complete Laravel + Livewire admin framework with multiple packages
(`filament/filament`, `tables`, `schemas`, `forms`, `infolists`, `actions`,
`notifications`, `widgets`, `support`).

### 2.1 Missing and partial areas

| Area | Status | Missing / partial gap |
|---|---|---|
| Panels | **Partial** | No full panel configuration: custom paths, branding/colors, dark mode, panel middleware, and panel auth config are incomplete. |
| Resource definition | **Partial** | Smaller resource model than Filament resource classes with form/table/infolist schemas, pages, policies, and relation managers. |
| Resource pages | **Partial** | No sub-navigation or full custom page customization. |
| Table columns | **Partial** | Has text, badge, boolean, date, datetime, long, link, money, and toggle column kinds; no icon, image, tags, progress, or color column kinds. |
| Search / sort / pagination | **Partial** | No configurable per-column search controls or full pagination options. |
| Table filters | **Partial** | No query-builder filter forms; filter options are statically declared by the resource. |
| Table actions | **Partial** | Has action buttons and action modals via `lycan:confirm`; no column/header actions beyond stubs. |
| Bulk actions | **Partial** | Built-in bulk delete/restore/force-delete; custom bulk action callbacks via `lycan:click` are supported but not modals. |
| Action types | **Partial** | No import/export or replicate action types. |
| Forms | **Partial** | Has text, email, number, date, datetime, password, textarea, select, checkbox, and hidden fields; no rich editor, file/image upload, repeater, builder, tags, key-value, color, slider, toggle buttons, or code editor. |
| Form layout | **Partial** | No tabs, wizards, grids, or split layouts. |
| Form validation | **Partial** | Rules: required/email/numeric/min/max/in; no unique/exists/date/image/file/regex/custom rules or field-level errors. |
| Infolists | **Partial** | Has text, badge, long, date, datetime, boolean, link, and money entry kinds; no relationships, images, repeaters, or collapsible sections. |
| Relation managers / relationship UI | **Partial** | Basic view-page relation managers only; no full relationship UI, select/checkbox lists, or nested relation pages. |
| Global search | **No** | Table-only search; no global search across resources, columns, or dot-notation relationships. |
| Dashboard widgets | **Partial** | Basic resource count cards and widget framework; no chart widgets. |
| Notifications | **Partial** | Basic notifications with mark-read; no full flash/database/broadcast notification API with actions. |
| Authentication | **Partial** | No registration, password reset, email verification, profile, or MFA UI in Zuma. |
| Authorization | **No** | No per-resource/model policies or panel access gates. |
| Multi-tenancy | **Partial** | Basic tenant scoping in the table/save engine; no full panel tenancy configuration. |
| Theming / accessibility | **Partial** | Fixed light theme baseline; no dark mode or i18n. |
| Testing helpers | **No** | No Zuma-specific testing helpers such as table record/action assertions. |
| Performance | **No** | No large-table benchmark or optimization data; datasets are small. |
| Extensibility | **No** | No plugin system or dynamic custom field/column registry. |

### 2.2 Highest-value Zuma gaps to close next

1. More column/field kinds (icon, image, tags, progress, color, relationship select).
2. Notifications API (flash/database), action modals, and custom bulk action callbacks.
3. Policies per resource and password-reset/profile flows.
4. Configurable pagination/column visibility, query-builder filter forms, and global search.
5. Widgets/charts, relation managers, and nested resources.

---

## 3. Lyvel vs Laravel 12: missing and partial areas

Laravel 12 (released February 2025) is a maintenance-focused major release: PHP 8.2+
minimum, minimal breaking changes, new React/Svelte/Vue starter kits (Inertia 2,
TypeScript, shadcn/ui, Tailwind) and Livewire starter kit (Flux UI, Volt), plus
WorkOS AuthKit starter variants (social auth, passkeys, SSO). It ships the full
Laravel component set (container, routing, Eloquent, queues, events, broadcasting,
cache, auth, validation, Blade, testing, Artisan, and more).

Lyvel is a Laravel-inspired framework written in Lymar. The tables below list
only areas where Lyvel is partial or missing.

### 3.1 Core architecture

| Laravel 12 feature | Lyvel status | Missing / partial gap |
|---|---|---|
| Service container | **Partial** | `Container.bind/singleton/instance/has/make` only; no auto-wiring, contextual binding, tagging, rebinding, or container events. |
| Service providers | **No** | Composition root is a hard-coded `bootstrap/app.lm`; no register/boot or deferred providers. |
| Facades | **No** | Direct frame/service references only. |
| Configuration / `.env` | **Partial** | `AppConfig` reads env via `std.env`; one config frame, no config files or cache. |
| Middleware | **Partial** | Middleware trait + global pipeline (CORS, throttle); auth is a route-group flag; no route-level middleware list/params/priority. |
| CSRF protection | **Partial** | Kernel checks `X-CSRF-Token`/`csrf_token`/`_token` on cookie-authenticated writes; `@csrf` Blade directive exists. |
| Error handling / exception handler | **No** | Plain `not_found`/error responses; no exception renderer, error pages, or logging hooks. |
| Logging | **Partial** | Text/JSON lines to file; no channels, rotation, stack drivers, or full PSR-3 level set. |
| HTTP client | **No** | Not present in the Lyvel framework; Lymar stdlib has lower-level networking. |
| String/collection/helper utilities | **Partial** | Lymar stdlib provides strings/collections; no Laravel `Str`/`Arr`/`Collection` fluent facade. |

### 3.2 Routing, HTTP, and controllers

| Laravel 12 feature | Lyvel status | Missing / partial gap |
|---|---|---|
| Route groups / prefixes / auth groups | **Partial** | Prefix stack + auth flag; no arbitrary middleware groups or domain/subdomain routing. |
| Route model binding | **Partial** | Explicit `router.bind("user", resolver)` only; no implicit type-hint binding from method signatures. |
| Request | **Partial** | Query/JSON/form/multipart parsing, uploaded files, signed URL verification; no streaming/raw body helpers/macros. |
| Response | **Partial** | HTML/JSON/text/redirect-like construction via headers; no file downloads, streams, or cookie helper on Response. |
| Middleware pipeline | **Partial** | Before/after phases; after hooks queue headers on Request (Lymar ownership constraint). |
| Form Request | **Partial** | `FormRequest` exists; `messages()` is not consumed by the validator. |
| Rate limiting | **Partial** | Global fixed-window `RateLimiter`; keyed by bearer token or `anon`; logical clock may not advance in server runtime. |
| CORS | **Partial** | Fixed `*` origin CORS middleware. |
| Route caching / route list | **Partial** | `route:list` exists; no route compilation or cache. |
| HTTP/2, HTTP/3, WebSocket server | **Partial** | Non-blocking HTTP/1.1 loop multiplexes slow clients and keep-alive/pipelined requests; H2/H3 polling support exists; WebSockets use `std.wss` on a separate port. |

### 3.3 Views and frontend

| Laravel 12 feature | Lyvel status | Missing / partial gap |
|---|---|---|
| Blade templates | **Partial** | Custom `.lv` engine: `{{ }}`, `{!! !!}`, `@if/@elif/@else/@endif`, `@foreach`, `@include`, `@extends/@section/@yield`, `@lycan`, `@component`. |
| Blade components / slots | **Partial** | File components with props + default `slot` + named slots (`@slot("name") ... @endslot`); no class components, attribute merging, or auto-discovery. |
| Blade directives | **Partial** | `@auth`/`@guest`, `@can`, `@csrf`, `@switch`/`@case`/`@default`, `@push`/`@stack`, `@lang`, `@empty`, `@php`; no arbitrary directive plugins. |
| Asset bundling | **Partial** | Registers styles/scripts and appends per-file content hash versions (`?v=<sha256_first_10_hex>` via `file_version()`) or global `LYVEL_ASSET_VERSION`; no Vite/HMR/minifier/manifest. |
| Translation / localization | **Partial** | Translator service, `@lang`, `LYVEL_LOCALE`/`LYVEL_FALLBACK_LOCALE`, bundled en/fr messages; no pluralization or runtime JSON catalogs. |
| Frontend starter kits / Inertia / Livewire / Flux | **No** | No Inertia, Livewire, or Flux starter kits; Lycan and Zuma use a different approach. |

### 3.4 Database and ORM

| Laravel 12 feature | Lyvel status | Missing / partial gap |
|---|---|---|
| Database drivers | **No** | `Database` is an in-memory table store; `to_sql()` only renders query strings. No SQLite/MySQL/Postgres/SQL Server driver. |
| Migrations + status/rollback/seed | **Partial** | Migrations are Lymar modules with `up/down`; commands exist; no migration batching/alter table/foreign keys/indexes. |
| Query builder | **Partial** | `where` ops, `select`, `order_by`, `limit`, `count`, `paginate`, CRUD, `to_sql`; no joins, group/having, subqueries, raw expressions, unions, chunks, or upserts. |
| Eloquent models | **Partial** | Frame models with `from_row`, `query`, `all`, `find`, `create`, `update_by_id`, `delete_by_id`, `to_json`; no property casting, accessors/mutators, hidden/appends, mass assignment protection, observers, or model events. |
| Relationships | **Partial** | `has_many`/`belongs_to`/`has_one`/`belongs_to_many` helpers; no morph/through relationships, eager loading (`with`), or lazy-loading prevention. |
| Transactions / locking | **No** | No transactional or locking support. |
| Factories | **Partial** | Factory helpers added alongside plain Lymar seeders; no faker-backed state or relationship factories. |
| Soft deletes / restore / force delete | **Partial** | Soft-delete, restore, force-delete and scoped queries exist; no global scope or observer hooks. |
| Automatic eager loading / date query helpers | **No** | No eager loading system at all. |

### 3.5 Authentication and security

| Laravel 12 feature | Lyvel status | Missing / partial gap |
|---|---|---|
| Guards and providers | **Partial** | Unified `AuthManager` with built-in `SessionGuard` + `TokenGuard`, custom `RequestGuard` via `use()`; credential store is in-memory `AuthGuard`, not Eloquent providers. |
| Password hashing | **Partial** | Salted iterated SHA-256 (`s1$...`/`s2$...`, 128 rounds); no bcrypt/argon2 drivers. |
| Password reset / email verification | **Partial** | Broker logic + expiring tokens exist; no routes, mail delivery, or UI flows. |
| Authorization | **No** | Only auth-required routes; no gates or per-model policies. |
| Registration / profile / MFA / passkeys / SSO | **Partial** | Registration/profile/account pages, `std.crypto` MFA (HMAC-SHA1 TOTP) and ECDSA P-256 passkeys, and an SSO redirect/state/callback manager exist; no email verification/reset delivery or external identity-provider flows. |
| Session drivers | **No** | Sessions live in memory per process; no database/redis persistence or cookie encryption by default. |
| Broadcasting auth / channels | **Partial** | WebSocket server exists, but no channel authorization, guards, or event broadcasting integration. |

### 3.6 Caching, queues, events, mail, storage, scheduling

| Laravel 12 feature | Lyvel status | Missing / partial gap |
|---|---|---|
| Cache | **Partial** | In-memory `CacheStore` with TTL, hits/misses, `forget`, `flush`, logical clock; no tags, lock API, increment, or file/database/redis drivers. |
| Queue | **Partial** | In-memory `Queue` with pending/failed, `max_tries`, batch push, retry, prune, rate limiter; `work_batch_parallel` drains via `concurrent(cores=4)` workers through channels and a `JobResult`-based merge (done/retry/failed). Sharing mutable `Queue` across tasks is not allowed so the worker takes from a local snapshot. No drivers/delays/chains/job middleware/delayed or scheduled dispatch. |
| Events/listeners | **Partial** | Synchronous `Dispatcher` + `EventListener` trait; no queued listeners, discovery, model events, or broadcasting. |
| Scheduler | **Partial** | Interval + 5-field cron, `without_overlapping`, `on_one_server`, `email_output`, fixed timezone offset; `schedule:run` evaluates logical clock; no daemon or sub-minute schedules. |
| Mail | **Partial** | `Mailer`/`Mailable` log to file and `storage/logs/mail.log`; queue job exists; no SMTP/API transports, templates, attachments, or real delivery. |
| Notifications | **Partial** | Dashboard notifications with mark-read state; no mail/database notification channels or queued delivery. |
| Broadcasting / Reverb / WebSockets | **Partial** | `std.wss`-based WebSocket server with callbacks/broadcast; no broadcaster drivers, private/presence channels, or client SDK. |
| File storage | **Partial** | Local/in-memory storage with sanitized paths; no S3/FTP drivers, symbolic links, or `/storage` serving route. |

### 3.7 Console, testing, and ecosystem

| Laravel 12 feature | Lyvel status | Missing / partial gap |
|---|---|---|
| Artisan CLI | **Partial** | Registry + 16 commands; no interactive prompts or option parser. |
| Test helpers (HTTP, database, mocking, fakes) | **Partial** | In-process HTTP test helpers and body/status/DB assertions; no mocking/fakes, test database refresh, HTTP client tests, or browser tests. |
| Packages / ecosystem (Sanctum, Passport, Horizon, Telescope, Pulse, Cashier, Scout, Socialite, Dusk, Octane) | **No** | Not present. |
| Reverb/WebSocket server | **Partial** | Custom native WebSocket layer; no Reverb-compatible protocol. |
| Community/plugin/package system | **No** | No package manager or plugin API in Lyvel. |

### 3.8 Suggested priority list for Laravel-parity gaps

1. **Persistent database driver** (SQLite/file or SQL bridge) + transactions + richer QueryBuilder/Eloquent relationships/eager loading.
2. **Authorization**: gates/policies + `@can`/`@auth`-style directives.
3. **Auth UX**: password reset, email verification, registration/profile pages, persistent sessions.
4. **Event broadcasting on WebSocket**: connect events/queues to WebSocket channels with private channel auth; consider TLS/wss support.
5. **Validation expansion**: unique/exists/date/image/file/regex/custom messages, FormRequest `messages()`.
6. **Queue/cache/scheduler drivers** (file/DB) and background worker daemon; real SMTP mailer.
7. **View engine**: `@csrf`, `@auth`, `@can`, `@empty`, `@switch`, stacks, named slots/components, localization.
8. **HTTP extras**: exception handler/error pages, cookies/redirects/files/streams on `Response`, per-route middleware declaration.
9. **Testing**: mocks/fakes, database refresh, dedicated Lycan/Zuma helpers.
10. **Artisan generators** (`make:model`, `make:controller`, etc.) and interaction helpers.

---

## 4. HTTP and WebSocket integration — partial and missing

- HTTP handler dispatch remains serialized because Lymar rejects sharing mutable `Application` state across concurrent tasks.
- `queue.lm` now runs `work_batch_parallel` with `concurrent(cores=4)` workers over a channel and a `JobResult` merge (kind: 1=done, 2=retry, 3=failed), but workers take from a local snapshot because the block owns the queue binding — real parallel drain depends on Lymar accepting that capture.
- `websocket.lm` and `main.lm` remain reverted: Q2/Q3 gaps (wss TLS, path routing, channel auth/subscriptions, ping/keepalive, event/queue-to-broadcast bridges) remain. No `set_tls`, `set_channel_auth`, `set_keepalive`, channel/broadcast listener, `_poll_keepalive`, or `_json_escape` helpers are implemented here.

## 5. Concurrency system: why parallel queues are hard in Lyvel

The Lymar `concurrent` system has these constraints that make parallel queue processing difficult:

1. **Captured bindings cannot be mutated**: A `concurrent` callable rejects mutation of captured `self`/frames. Only channels are shared across tasks.
2. **No method calls with `self` inside `task`**: A method like `q.take_head()` is rejected because `self` is a captured mutable binding. A free function `take_head(q: Queue)` must be used instead.
3. **Queue ownership**: The `concurrent` block owns its bindings. Workers cannot read the actual queue — they must operate on a local snapshot that is discarded after the block.
4. **Result collection via channels**: Workers send results (JobResult with kind: 1=done, 2=retry, 3=failed) through a channel. The caller merges results after the block.
5. **Snapshot approach rejected**: An attempt to implement `work_batch_parallel` with `concurrent(cores=4)` workers over a channel and a `JobResult` merge was made, but Lymar rejected the mutable `Queue` snapshot passed into the concurrent block (`Ownership error: concurrent callable mutates captured binding 'q'`). The current `work_batch_parallel` implementation falls back to calling `work_all` sequentially.

**Status**: Partial. The concurrent queue drain is not working due to Lymar's ownership restrictions. The queue has all the data structures (pending, failed, JobResult frame, channel primitives) needed for a concurrent implementation, but the ownership checker prevents sharing mutable state into tasks.
