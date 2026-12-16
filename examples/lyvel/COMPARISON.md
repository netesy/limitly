# Lyvel framework comparison: missing and partial features

This document lists only missing or partial features when comparing:

1. **Zuma** (Lyvel's admin panel engine, `src/framework/zuma`) with **Filament PHP 4** (`filament/filament` 4.x).
2. **Lyvel** (`examples/lyvel`) with **Laravel 12**.
3. **The Lycan component system** and the **non-reactive component system**.

Status values used in the tables:

- **Yes** — implemented and working.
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

### 2.1 Implemented areas

| Area | Status | Notes |
|---|---|---|
| Authentication | **Yes** | Zuma login works: session-based auth with credential checking, CSRF protection, and redirect to dashboard on success. |
| Resource definition | **Partial** | Resource contract with form/table/infolist schemas, relation managers, panels, custom pages, widgets, and themes. |
| Table (list view) | **Partial** | Reactive Lycan table with search, sort, pagination, filters, bulk selection, bulk delete/restore/force-delete, soft deletes, nested resources, and tenant scoping. |
| Forms (create/edit) | **Partial** | Server-rendered forms with field-level validation, unique/exists DB rules, field-level error rendering, form sections, and many field types. |
| Infolists (view page) | **Partial** | Read-only detail page with text, badge, long, date, datetime, boolean, toggle, link, money, rich text, images, repeaters, collapsible sections, and relationship-resolved entries. |
| Relation managers | **Partial** | View-page relation managers with rich detail labels and dedicated relation pages; column/infolist relation resolution shows related record detail. |
| Global search | **Partial** | `/zuma/global-search` endpoint searches across all registered resources and their searchable columns; returns JSON results. |
| Dashboard | **Partial** | Resource count cards, widgets, sub-navigation breadcrumbs, and panel system. |
| Custom pages | **Partial** | View-template-driven and raw HTML custom pages with subnav breadcrumb support. |
| Plugin system | **Partial** | Lymar-native plugin registry with `PluginEntry` + `PluginContext` capability-gated facade exists; blog plugin compiles; registry compiles via workaround. Not wired into app bootstrap; cross-module function reference typing is a compiler limitation. |

### 2.2 Missing and partial areas

| Area | Status | Missing / partial gap |
|---|---|---|
| Panels | **Partial** | Panel system with resources, pages, widgets, and themes exists; missing custom paths, branding/colors, dark mode, panel middleware, and panel auth config. |
| Search / sort / pagination | **Partial** | Table-level search, sort, per-page selection, and pagination work; missing configurable per-column search controls and full pagination options. |
| Table filters | **Partial** | Select and ternary filters work; filter options are statically declared by the resource; no query-builder filter forms. |
| Bulk actions | **Partial** | Built-in bulk delete/restore/force-delete; custom bulk action callbacks via `lycan:click` are supported but not modals. |
| Action types | **Partial** | View, edit, delete, restore, force-delete, and custom button actions exist; no import/export or replicate action types. |
| Forms | **Partial** | Has text, email, number, date, datetime, password, textarea, select, multiselect, checkbox, hidden, boolean/toggle, file/image upload, rich text, tags, color picker, slider, code editor, and key-value fields; field-level error rendering added; missing repeater, builder, toggle buttons, tabs, wizards, grids, split layouts, regex/date comparison/file size/type validation. |
| Relationship form fields | **No** | No select/checkbox lists for has_many/belongs_to relationship selection in forms (e.g., choosing a user from a dropdown of existing users). |
| Repeater form fields | **No** | Infolist repeater entries exist; form repeater fields (repeating groups of fields) are not implemented. |
| Notifications | **Partial** | Basic in-memory notifications with mark-read and flash notifications; optional database-backed notifications via `use_database_notifications()`; no notification actions or persistent user-specific notifications. |
| Authorization | **No** | No per-resource/model policies or panel access gates. |
| Multi-tenancy | **Partial** | Basic tenant scoping in the table/save engine; no full panel tenancy configuration. |
| Theming / accessibility | **Partial** | Fixed light theme baseline with CSS custom properties; no dark mode or i18n. |
| Testing helpers | **No** | No Zuma-specific testing helpers such as table record/action assertions. |
| Performance | **No** | No large-table benchmark or optimization data; datasets are small. |
| Extensibility | **Partial** | Plugin system started: `PluginEntry`, `PluginContext`, blog plugin, and synced registry exist; registry compiles via workaround. Runtime plugin dispatch is not wired into the app bootstrap; dynamic custom field/column registry does not exist. |

### 2.3 Highest-value Zuma gaps to close next

1. Authorization: per-resource/model policies or panel access gates.
2. Relationship form fields: select/checkbox lists for has_many/belongs_to selection.
3. Repeater form fields: repeating groups of fields in create/edit forms.
4. Forms: builder, toggle buttons, tabs, wizards, grids, split layouts.
5. Form validation: regex/date comparison/file size/type validation.
6. Notifications API: notification actions, persistent user-specific notifications.
7. Configurable pagination/column visibility, query-builder filter forms.
8. Widgets/charts.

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
| Middleware | **Partial** | Middleware trait + global pipeline (CORS, throttle); auth is a route-group flag; `HttpKernel` has `add_middleware`/`get_middleware`; no route-level middleware list/params/priority. |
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
| Blade directives | **Partial** | `@auth`/`@guest`, `@can`, `@csrf`, `@switch`/`@case`/`@default`, `@push`/`@stack`, `@lang`, `@empty`, `@lm`; no arbitrary directive plugins. |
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
| Registration / profile / MFA / passkeys / SSO | **Partial** | Zuma login works (session auth + credential check + CSRF + redirect). Registration/profile/MFA/passkeys/SSO pages exist in the framework but Zuma does not yet expose them as admin panel features. |
| Session drivers | **No** | Sessions live in memory per process; no database/redis persistence or cookie encryption by default. |
| Broadcasting auth / channels | **Partial** | WebSocket server exists, but no channel authorization, guards, or event broadcasting integration. |

### 3.6 Caching, queues, events, mail, storage, scheduling

| Laravel 12 feature | Lyvel status | Missing / partial gap |
|---|---|---|
| Cache | **Partial** | In-memory `CacheStore` with TTL, hits/misses, `forget`, `flush`, logical clock; no tags, lock API, increment, or file/database/redis drivers. |
| Queue | **Partial** | In-memory `Queue` with pending/failed, `max_tries`, batch push, retry, prune, rate limiter; `work_batch_parallel` currently falls back to sequential `work_all`. A concurrent version was attempted but rejected by Lymar's ownership checker (mutable queue snapshot cannot be shared into tasks). No drivers/delays/chains/job middleware/delayed or scheduled dispatch. |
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
| Community/plugin/package system | **Partial** | No package manager; plugin support started with `PluginEntry`, `PluginContext`, blog plugin, and synced registry. Registry compiles via workaround; runtime plugin dispatch is not wired into the app bootstrap. |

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

## 4. Plugin system — partial and blocked

The Lyvel plugin system is a Lymar-native package registry. Each plugin is a Lymar package whose `lymar.nol` carries a `lyvel:` manifest section. The framework's `plugin:sync` command scans `lymar.lock` and generates `src/plugins/registry.lm` with static imports of each entry module and a `PluginEntry` row per plugin.

Generated registry entries carry three entry functions on each `PluginEntry`:
- `manifest_fn: (fn(): PluginManifest)` — the plugin's static manifest.
- `register_fn: (fn(): nil)` — the plugin's registration hook.
- `boot_fn: (fn(): nil)` — the plugin's boot hook.

**Status**: Started but not complete.

### 4.1 What works

- `PluginEntry` frame and `PluginContext` capability-gated facade are defined.
- `PluginContext` exposes router, view, lycan, zuma, assets, events, db, config, middleware, scheduler, queue, mailer, and console accessors gated by declared capabilities.
- Blog plugin compiles: `ViewEngine` import added to `examples/plugins/blog/src/blog_plugin.lm` and synced to `examples/plugins/blog/blog_plugin.lm`.
- Plugin registry `entries()` function compiles when entry functions are called first and their return values stored in locals before the `PluginEntry` constructor call.

### 4.2 Current compiler blocker

The plugin registry fails to compile when `PluginEntry(...)` is called directly with cross-module `pub fn` references (`_p0.manifest`, `_p0.register`, `_p0.boot`) as function-typed constructor arguments. The Lymar compiler treats these as unknown expressions rather than typed function values.

Workaround implemented: the generated `entries()` function now calls each entry function first and stores the result in a typed local before the `PluginEntry` constructor call:

```lm
var m: PluginManifest = _p0.manifest();
var r: nil = _p0.register();
var b: nil = _p0.boot();
return [PluginEntry(..., m, r, b)] as [PluginEntry];
```

This compiles the registry. The underlying limitation — typed cross-module function references in constructor/typed-field positions — remains in the Lymar compiler.

### 4.3 Missing

- No package manager or plugin API in Lyvel (see Section 3.7).
- `plugin:sync` is a generator command, not a full package discovery system.
- Plugin runtime execution (`register`/`boot` dispatch through `PluginContext`) is defined but not wired into the application bootstrap.
- The cross-module function reference typing limitation is tracked in `bugs.md`.

---

## 5. HTTP and WebSocket integration — partial and missing

- HTTP handler dispatch remains serialized because Lymar rejects sharing mutable `Application` state across concurrent tasks.
- `queue.lm` has `work_batch_parallel` which currently falls back to `work_all` (sequential). A concurrent version was attempted but rejected by Lymar's ownership checker: the mutable `Queue` snapshot cannot be shared into task closures. See Section 6.
- `websocket.lm` and `main.lm` remain reverted: Q2/Q3 gaps (wss TLS, path routing, channel auth/subscriptions, ping/keepalive, event/queue-to-broadcast bridges) remain. No `set_tls`, `set_channel_auth`, `set_keepalive`, channel/broadcast listener, `_poll_keepalive`, or `_json_escape` helpers are implemented here.

## 6. Concurrency system: why parallel queues are hard in Lyvel

The Lymar `concurrent` system enforces a channel-based sharing model. Mutable frames cannot be captured by concurrent tasks — only channels can be shared. This is a **safety feature, not a bug**: it prevents data races by ensuring that mutable state is never accessed concurrently without synchronization.

**Why allowing mutation of captured `self`/frames would not work safely:**

1. **Data races**: If multiple tasks could mutate the same frame concurrently, you'd have race conditions. Two workers pulling from the same queue would both read `pending[0]` and both try to remove it, losing jobs or crashing.
2. **Ownership model**: Lymar's model requires that the `concurrent` block owns its bindings. This is similar to Rust's ownership or Go's "share memory by communicating" philosophy.
3. **Workarounds exist but are limited**:\
   - **Snapshot approach**: Create a local copy of the queue, let workers operate on it, merge results after. This is what was attempted but rejected because even the snapshot is a mutable capture.\
   - **Actor model**: Send jobs through a channel to a single worker task. This works but isn't true parallelism.\
   - **Atomic operations**: Not available for complex types like Queue.

**Conclusion**: The restriction is correct. True parallel queue drain would require either:
- Lymar to add proper shared-memory concurrency primitives (locks, atomic collections)
- An actor-model design where a single task owns the queue and workers send/receive via channels
- Accepting the sequential fallback as the stable implementation

**Status**: Partial. `work_batch_parallel` falls back to sequential `work_all`. The concurrent implementation is blocked by Lymar's ownership model, which is a safety feature.
