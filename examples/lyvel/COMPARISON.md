# Lyvel framework comparison

This document compares:

1. **Zuma** (Lyvel's admin panel engine, `src/framework/zuma`) with **Filament PHP 4** (`filament/filament` 4.x).
2. **Lyvel** (`examples/lyvel`) with **Laravel 12**.
3. The **Lycan component system** and the **non-reactive component system**.

Status values used in the tables:

- **Yes** — implemented and covered by the Lyvel feature suite.
- **Partial** — a smaller version exists, or only part of the feature exists.
- **No** — not implemented.

---

## 1. Component system status

### 1.1 Lycan reactive components — implemented

The reactive, server-driven component system is implemented in
`src/framework/lycan/lycan.lm` and `resources/lycan/lycan.js`.

| Capability | Status | Notes |
|---|---|---|
| Register a component (`LycanEngine.register`) | Yes | Name, view, initial state, `on_action`, `on_compute`, `on_data`. |
| Mount a component (`mount`, `mount_all`, `@lycan("name")`) | Yes | Renders `<div lycan:id="..." lycan:snapshot="...">`. |
| Signed snapshot state | Yes | JSON state + FNV-1a checksum; tested for tamper rejection (419). |
| Client actions | Yes | `lycan:click`, `lycan:submit`, `lycan:model`, `lycan:model.live`, `lycan:poll`, `lycan:upload`, `lycan:confirm`. |
| Server update endpoint | Yes | `POST /lycan/update`, `POST /lycan/upload`. |
| Validation error bag + events | Yes | `_errors` and `_dispatch` state keys; browser events dispatched. |
| URL query sync | Yes | `_url_query` / `query` value. |
| DOM morphing | Yes | `lycan.js` morphs children and preserves focus. |
| Zuma integration | Yes | Each resource table is a Lycan component (`zuma-table-<slug>`). |

Current reactive-component limits:

- Snapshots use **FNV-1a**, not an HMAC or cryptographic signature.
- State values are strings only (`{str: str}`); nested arrays/objects are not first-class.
- `lycan:poll` always polls every 5000 ms; interval suffixes are not parsed.
- No debounce for `lycan:model.live`, no loading/disabled state, no component lifecycle hooks.
- Uploads have no size/type validation and are stored as text.
- Components are registered in code, not discovered from a directory or class annotations.

### 1.2 Non-reactive components — implemented in this change

Previously only `@include("partials.footer")` partials and reactive `@lycan(...)` mounts existed.
There was no way to pass props/slots or register a reusable static component.

Added:

- `@component("name", "key=value; key2=$dataKey") ... @endcomponent` in
  `src/framework/view/view.lm`.
- Prop parsing: `$key` reads a view-data key; values containing `{{ ... }}`
  are interpolated; literals are passed through.
- Rendered body becomes `slot` (available as `{!! slot !!}` in the component view).
- `LycanEngine.register_component(name, view_name, default_props)`,
  `LycanEngine.render_component(name, props, slot)`, `component_names()`.
- Component views in `resources/views/components/`: `alert.lv`, `badge.lv`.
- Registered at boot in `bootstrap/app.lm` (`alert`, `badge`).
- Non-reactive components render once: **no** `lycan:id`, **no** snapshot, **no** client runtime.

Not implemented yet for non-reactive components:

- Named slots, component attributes/class merging, scoped slots, dynamic component names.
- Class-based components and auto-discovery.
- Dedicated component unit-test helpers (covered by `ViewEngine`/`LycanEngine` calls in `feature_test.lm`).

---

## 2. Zuma vs Filament PHP 4

Zuma is a small, compile-time-checked admin resource engine built on Lyvel + Lycan.
Filament 4 is a complete Laravel + Livewire admin framework with multiple packages
(`filament/filament`, `tables`, `schemas`, `forms`, `infolists`, `actions`,
`notifications`, `widgets`, `support`).

### 2.1 Feature comparison

| Area | Zuma (current) | Filament PHP 4 | Gap |
|---|---|---|---|
| Stack | Lymar + Lyvel + Lycan, server-rendered HTML | PHP/Laravel + Livewire 3 + Alpine + Tailwind v4 | Different stack; Zuma has far fewer layers and no JS build. |
| Panels | One fixed `/zuma` panel | Multiple panels, custom paths, branding, colors, dark mode, middleware, auth config | **No panel configuration or multi-panel support.** |
| Resource definition | `AdminResource` trait: `slug`, `title`, `icon`, `columns`, `fields`, `actions`, `rows`, `save`, `remove` | Resource classes with form/table/infolist schemas, pages, policies, relation managers | Zuma is compile-time checked but much smaller. |
| Resource pages | List, Create, Edit, read-only View page with infolist | List, Create, Edit, View; custom pages; sub-navigation; nested resources | No custom pages, sub-navigation or nested resources. |
| Table columns | `text`, `badge`, `hidden`; sortable/searchable flags | Many column types (text, icon, image, badge, toggle, date/time, money, color, tags, progress, etc.) + custom columns | **Most column types missing.** |
| Table search / sort / pagination | Yes, via Lycan snapshot state; 15 rows fixed | Searchable columns, sortable columns, pagination options, default primary-key sort | Zuma lacks configurable pagination/column search controls. |
| Table filters | Yes: schema `select` and `ternary` filters via Lycan state (`f_<key>`); Reset clears them | Query, select, ternary filters; filter forms | No query-builder filter forms; filter options are statically declared by the resource. |
| Table actions | View, Edit, Delete with confirm; custom button is non-functional | Record actions, header actions, bulk actions, column actions, modals | No modals or column/header actions; custom record action button is a stub. |
| Bulk actions | Yes: schema `bulk_actions()` renders a selection bar; select-page checkbox, grouped row checkboxes, clear selection, bulk delete selected rows with confirm, `zuma:bulk-deleted` toast | Bulk actions with modals, custom callbacks, select-all across pages | Only bulk delete is built in; no custom bulk action callbacks or modals. |
| Action types | Small schema (`view`, `edit`, `delete`, `bulk_delete`, custom) | Create, Edit, View, Delete, Replicate, Force-delete, Restore, Import, Export, custom | **No import/export, replicate, restore/soft-delete flows.** |
| Forms | `text`, `email`, `select`, `textarea`; classic POST | Large field library: text, select, checkbox, toggle, radio, datetime, file upload, rich editor (TipTap), markdown, repeater, builder, tags, key-value, color, slider, toggle buttons, code editor, hidden, etc. | **Most field types missing.** |
| Form layout | Flat list of fields | Sections, grids, tabs, wizards, split layouts | **No layout composition.** |
| Form validation | `required`, `email` checked in `save` (schema rules string exists but is not fully interpreted) | Integrated Laravel validation, field-level errors, custom rules | **Partial validation only.** |
| Infolists | Yes: schema `infolist()` entries (`text`, `badge`, `long`, `hidden`) rendered on the read-only View page; falls back to visible columns if omitted | Entry components for read-only record views | Only four entry kinds; no relationships, images, repeaters, or collapsible sections. |
| Relation managers / relationship UI | No | Relation managers, relation pages, select/checkbox lists for relationships, nested resources | **Missing.** |
| Global search | No | Search across resources and columns, including dot-notation relationships | **Table-only search; no global search.** |
| Dashboard widgets | Resource count cards only | Stats overview, charts, table widgets, custom widgets | **No widget framework or charts.** |
| Notifications | Delete toast (`zuma:deleted`); flash query param `saved=1` | Flash, database and broadcast notifications with actions | **No notification API.** |
| Authentication | Login/logout through unified `AuthManager` + session; CSRF protected writes | Login, registration, password reset, email verification, profile, MFA (TOTP/email) | **No registration, reset, verification, profile or MFA UI.** |
| Authorization | Authenticated-session gate only | Policies per resource/model, panel access gates | **No per-resource/model policies.** |
| Multi-tenancy | No | Panel tenancy with automatic tenant scoping | **Missing.** |
| Theming / accessibility | Single unified `lyvel.css` theme | Tailwind v4, `oklch` theming, dark mode, dynamic headings/contrast | Zuma has one fixed light theme, no dark mode/i18n. |
| Testing helpers | Indirect feature tests over HTTP/Lycan endpoints | Livewire/Filament test helpers (`assertCanSeeTableRecords`, action calls, etc.) | **No Zuma-specific testing helpers.** |
| Performance | Small in-memory dataset, server-rendered tables | Filament v4 reports ~2–3x faster large-table rendering | No benchmark comparison; datasets are small. |
| Extensibility | `AdminResource` trait + schema frames; engine switch statements must be extended for new kinds | Plugin ecosystem, custom components/themes/macros | **No plugin system or dynamic custom field/column registry.** |

### 2.2 What Zuma already matches or does differently

- Zuma resources are **compile-time checked** (`AdminResource` trait signatures); Filament relies on PHP conventions/runtime wiring.
- Zuma's table is a **Lycan component**, so sorting/search/paging/delete reuse one snapshot/update pipeline instead of Livewire.
- Zuma is a **single unified visual system** (`lyvel.css`) shared with public pages and Lycan components.
- Zuma has **CSRF enforcement** on cookie-authenticated writes and reuses the unified auth manager.

### 2.3 Highest-value Zuma gaps to close next

1. More column/field kinds (boolean/toggle, date/time, textarea already, file/image, relationship select).
2. Notifications API (flash/database), action modals, and custom bulk action callbacks.
3. Policies per resource and password-reset/profile flows.
4. Configurable pagination/column visibility, query-builder filter forms, and global search.
5. Widgets/charts, relation managers, and nested resources.

---

## 3. Lyvel vs Laravel 12

Laravel 12 (released February 2025) is a maintenance-focused major release: PHP 8.2+
minimum, minimal breaking changes, new React/Svelte/Vue starter kits (Inertia 2,
TypeScript, shadcn/ui, Tailwind) and Livewire starter kit (Flux UI, Volt), plus
WorkOS AuthKit starter variants (social auth, passkeys, SSO). The framework itself
ships the full Laravel component set (container, routing, Eloquent, queues, events,
broadcasting, cache, auth, validation, Blade, testing, Artisan, etc.).

Lyvel is a Laravel-inspired framework written in Lymar. It implements the core
request lifecycle and a broad subset of Laravel's APIs in one statically typed
codebase, with an in-memory database, a custom template engine, Lycan reactive
components and Zuma.

### 3.1 Core architecture

| Laravel 12 feature | Lyvel status | Notes |
|---|---|---|
| Service container (bind, singleton, instance, auto-wiring, contextual binding, tagging, providers) | **Partial** | `Container.bind/singleton/instance/has/make` only; no auto-wiring, contextual binding, tagging, rebinding, or container events. |
| Service providers (register/boot, deferred providers) | **No** | Composition root is a hard-coded `bootstrap/app.lm`. |
| Facades | **No** | Direct frame/service references instead. |
| Configuration / `.env` | **Partial** | `AppConfig` reads env via `std.env`; one config frame, no config files/cache. |
| Middleware (global, groups, route middleware, params, priority) | **Partial** | Middleware trait + global pipeline (CORS, throttle); auth is a route-group flag; no route-level middleware list/params/priority. |
| CSRF protection | **Partial** | Kernel checks `X-CSRF-Token`/`csrf_token`/`_token` on cookie-authenticated POST/PUT/PATCH/DELETE (419); no `@csrf` Blade directive. |
| Error handling / exception handler | **No** | Plain `not_found`/error responses; no exception renderer, error pages, or logging hooks. |
| Logging | **Partial** | `Logger` text/JSON lines to file; no channels, rotation, stack drivers, or PSR-3 style levels beyond debug/info/warn/error. |
| HTTP client | **No** | Not present in Lyvel framework (Lymar stdlib has lower-level networking). |
| String/collection/helper utilities | **Partial** | Lymar stdlib provides strings/collections; no Laravel `Str`/`Arr`/`Collection` fluent facade. |

### 3.2 Routing, HTTP, and controllers

| Laravel 12 feature | Lyvel status | Notes |
|---|---|---|
| GET/POST/PUT/PATCH/DELETE routes | **Yes** | `Router` + named routes. |
| Route parameters | **Yes** | Canonical `<name>` syntax only; legacy `{name}` and `{{name}}` removed. |
| Route groups / prefixes / auth groups | **Partial** | Prefix stack + auth flag; no arbitrary middleware groups or domain/subdomain routing. |
| Named routes + URL generation | **Yes** | `route_url`, query params, `signed_url` (HMAC-SHA256). |
| Route model binding | **Yes** | Explicit `router.bind("user", resolver)`; no implicit type-hint binding from method signatures. |
| Controllers | **Yes** | Thin frame controllers; actions bound by string in `HttpKernel`. |
| Request (query, JSON, form, multipart, files, headers) | **Partial** | Query/JSON/form/multipart parsing, uploaded files, signed URL verification; no streaming/raw body helpers/macros. |
| Response (HTML/JSON/text/redirect/cookies/files/streams) | **Partial** | HTML/JSON/text/redirect-like construction via headers; no file downloads, streams, or cookie helper on Response. |
| Middleware pipeline | **Partial** | Before/after phases; after hooks queue headers on Request (Lymar ownership constraint). |
| Form Request (`authorize`, `rules`) | **Partial** | `FormRequest` exists; `messages()` is not consumed by the validator. |
| Rate limiting | **Partial** | Global `ThrottleMiddleware` with fixed-window `RateLimiter`; keyed by bearer token or `anon`; logical clock may not advance in server runtime. |
| CORS | **Partial** | Fixed `*` origin CORS middleware. |
| Route caching / route list | **Partial** | `route:list` exists; no route compilation/cache. |
| HTTP/2, HTTP/3, WebSocket server | **Partial** | Underlying Lymar HTTP server supports H1/H2/H3 polling; WebSocket added on a separate port (see §4). |

### 3.3 Views and frontend

| Laravel 12 feature | Lyvel status | Notes |
|---|---|---|
| Blade templates | **Partial** | Custom `.lv` engine: `{{ }}`, `{!! !!}`, `@if/@elif/@else/@endif`, `@foreach`, `@include`, `@extends/@section/@yield`, `@lycan`, `@component`. |
| Blade components / slots | **Partial** | File components with props + single default `slot` (`@component`); no named slots, class components, attributes, or auto-discovery. |
| Blade directives (`@auth`, `@can`, `@csrf`, `@empty`, `@switch`, `@php`, stacks) | **No** | Only the subset listed above. |
| Layouts | **Yes** | `layouts/app.lv`, `layouts/lycan.lv`, `layouts/zuma.lv`. |
| Asset bundling (Vite/HMR, manifest) | **Partial** | `AssetManager` registers styles/scripts and appends per-file content hash versions or global `LYVEL_ASSET_VERSION`; no Vite/HMR/minifier/manifest. |
| Translation/localization | **No** | Not implemented. |
| Frontend starter kits / Inertia / Livewire / Flux | **No (different approach)** | Lycan provides server-driven reactive components instead of Livewire; Zuma provides the admin panel. |

### 3.4 Database and ORM (Eloquent vs Lyvel)

| Laravel 12 feature | Lyvel status | Notes |
|---|---|---|
| Database drivers (SQLite/MySQL/Postgres/SQL Server) | **No** | `Database` is an in-memory table store; `to_sql()` only renders query strings. |
| Migrations + status/rollback/seed | **Partial** | Migrations are Lymar modules with `up/down`; commands `migrate`, `migrate:rollback`, `migrate:status`, `db:seed`; no migration batching/alter table/foreign keys/indexes. |
| Query builder | **Partial** | `where` ops (`eq/ne/lt/gt/lte/gte/like/in/not_in/is_null/is_not_null`), `select`, `order_by`, `limit`, `count`, `paginate`, CRUD, `to_sql`; no joins, group/having, subqueries, raw expressions, unions, chunks, upserts. |
| Eloquent models | **Partial** | Frame models with `from_row`, `query`, `all`, `find`, `create`, `update_by_id`, `delete_by_id`, `to_json`; no property casting, accessors/mutators, hidden/appends, mass assignment protection, observers/model events. |
| Relationships | **Partial** | `user.posts()` (has_many) and `post.author()` (belongs_to) helpers; no belongsToMany/hasOne/morph/through/eager loading (`with`) or lazy-loading prevention. |
| Transactions / locking | **No** | No transactional support. |
| Factories | **No** | Seeders are plain Lymar functions. |
| Soft deletes / restore / force delete | **No** | Not implemented. |
| Automatic eager loading / date query helpers (Laravel 12.x) | **No** | No eager loading system at all. |

### 3.5 Authentication and security

| Laravel 12 feature | Lyvel status | Notes |
|---|---|---|
| Guards and providers | **Partial** | Unified `AuthManager` with built-in `SessionGuard` + `TokenGuard`, custom `RequestGuard` via `use()`; credential store is `AuthGuard` (in-memory), not Eloquent providers. |
| Session auth + login/logout | **Yes** | `SessionStore` in-memory sessions; CSRF rotation on login; Zuma login/logout UI. |
| Personal access tokens / bearer API auth | **Yes** | `issue_token`, `resolve_token`, `revoke_token`, abilities, static API token; Sanctum-like but in-memory. |
| Password hashing | **Partial** | Salted iterated SHA-256 (`s1$...`, 128 rounds); no bcrypt/argon2 drivers. |
| Password reset / email verification | **Partial** | Broker logic + expiring tokens exist in `AuthGuard`/`AuthManager`; no routes, mail delivery, or UI flows. |
| Signed URLs | **Yes** | HMAC-SHA256 `sign_url` / `signed_url` / `has_valid_signature`. |
| Signed / encrypted cookies | **Yes** | HMAC-signed and AES-256-GCM encrypted cookie helpers in `security.lm`. |
| Authorization (gates/policies) | **No** | Only auth-required routes; no gates or per-model policies. |
| Registration / profile / MFA / passkeys / SSO | **No** | Only Zuma admin login exists. |
| Session drivers (database/redis) | **No** | Sessions live in memory per process; no persistence or cookie encryption by default. |
| Broadcasting auth / channels | **Partial** | WebSocket server exists, but no channel authorization, guards, or event broadcasting integration. |

### 3.6 Caching, queues, events, mail, storage, scheduling

| Laravel 12 feature | Lyvel status | Notes |
|---|---|---|
| Cache (TTL, tags, atomic locks, drivers) | **Partial** | In-memory `CacheStore` with TTL, hits/misses, `forget`, `flush`, logical clock; no tags, lock API, increment, or file/database/redis drivers. |
| Queue (drivers, retries, batches, delays, chains, middleware) | **Partial** | In-memory `Queue` with pending/failed, `max_tries`, batch push, retry, prune, rate limiter; `work_batch_parallel` is sequential; no drivers/delays/chains/job middleware. |
| Events/listeners | **Partial** | Synchronous `Dispatcher` + `EventListener` trait; no queued listeners, discovery, model events, or event broadcasting. |
| Scheduler | **Partial** | Interval + 5-field cron, `without_overlapping`, `on_one_server`, `email_output`, fixed timezone offset; `schedule:run` evaluates logical clock; no daemon or sub-minute schedules. |
| Mail | **Partial** | `Mailer`/`Mailable` log to file and `storage/logs/mail.log`; queue job exists; no SMTP/API transports, templates, attachments, or real delivery. |
| Notifications | **No** | Not implemented. |
| Broadcasting / Reverb / WebSockets | **Partial** | New native WebSocket server with callbacks/broadcast; no broadcaster drivers, private/presence channels, or client SDK. |
| File storage | **Partial** | `StorageDisk` local root + in-memory fallback, sanitized paths, `url()` returns `/storage/...`; no S3/FTP drivers, symbolic links, or `/storage` serving route. |

### 3.7 Console, testing, and ecosystem

| Laravel 12 feature | Lyvel status | Notes |
|---|---|---|
| Artisan CLI | **Partial** | `Artisan` registry + 16 commands: `about`, `route:list`, `migrate`, `migrate:rollback`, `migrate:status`, `db:seed`, `cache:clear`, `queue:work` (`--loop`, `--sleep`), `queue:list`, `queue:failed`, `queue:retry`, `queue:prune-failed`, `schedule:list`, `schedule:run`, `event:list`, `test`. No interactive prompts or option parser. |
| Test helpers (HTTP, database, mocking, fakes) | **Partial** | `FeatureTest` in-process GET/POST/PUT/DELETE, body/status/DB assertions on `std.testing`; no mocking/fakes, test database refresh, HTTP client tests, or browser tests. |
| Packages / ecosystem (Sanctum, Passport, Horizon, Telescope, Pulse, Cashier, Scout, Socialite, Dusk, Octane) | **No** | Not present. |
| Reverb/WebSocket server | **Partial** | Custom native WebSocket layer; no Reverb-compatible protocol. |
| Community/plugin/package system | **No** | No package manager or plugin API in Lyvel. |

### 3.8 Lyvel strengths / differentiators

- **Statically typed Lymar frames/traits** with compile-time contract checks (resources, middleware, jobs, test kernel contract).
- **Own HTTP server loop** with HTTP/1.1, HTTP/2, HTTP/3 polling support from Lymar's stdlib, plus a native WebSocket server on a separate port.
- **Lycan** server-driven reactive components with snapshot checksums and DOM morphing.
- **Zuma** admin panel integrated with the same asset/auth/component stack.
- **Unified asset versioning** with content hashes and automatic head/body injection.
- **Built-in security helpers** (salted password hashing, CSRF, signed URLs, signed/encrypted cookies).

### 3.9 Suggested priority list for Laravel-parity gaps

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

## 4. Native WebSocket (WSS) integration

Added `src/framework/websocket/websocket.lm` using Lymar's built-in native
WebSocket resource (`std.resource` `RT_WEBSOCKET`, operations `ACCEPT`, `POLL`,
`READ`, `WRITE`, `CLOSE`) rather than the current `std.wss` umbrella module.

Notes:

- `std.wss` (`std/wss/client.lm`, `std/wss/server.lm`) currently fails to compile
  with this compiler version (uses reserved keyword `frame` as an identifier and
  the server module is out of sync with the resource API). The framework layer
  therefore calls the native resource directly.
- `WebSocketServer` binds `LYVEL_WS_PORT` (default `8081`) and runs alongside
  the HTTP server loop in `src/main.lm`. `poll()` accepts connections and reads
  one pending message per client per tick.
- Application wiring in `bootstrap/app.lm`:
  - `on_open` sends `{"type":"welcome","id":"ws-<n>"}`.
  - `on_message` echoes the message.
  - `send_to(conn_id, text)` and `broadcast(text)` are available for app code.
- Verified live: HTTP server on `LYVEL_PORT` returned 200, and a raw WebSocket
  client received `HTTP/1.1 101 Switching Protocols`, the welcome JSON, and an
  echoed text message.
- Not yet implemented: `wss://` TLS termination (use a TLS proxy), path routing
  per WebSocket endpoint (one endpoint per server port), channel
  subscriptions/auth, ping/pong keepalive timers, backpressure, and
  event/queue-to-broadcast bridges.

---

## 5. Verification

Feature suite command (from `examples/lyvel`):

```bash
LYMAR_HOME=/tmp/lyv_home ../../bin/lymar_boot run -I ../.. src/tests/feature_test.lm
```

Result after these changes: **214 passed, 0 failed**.

Covered additions:

- `<param>` route placeholders only; legacy `{id}` no longer matches as a param.
- `@component` props/slots and Lycan non-reactive component rendering without snapshots.
- WebSocket server bind/listen/poll/stop lifecycle (plus live client test outside the suite).
- Zuma table filters (role filter + reset), select-page and bulk delete actions, `zuma:bulk-deleted` dispatch, and grouped checkbox support in `lycan.js`.
- Zuma read-only View page (`/zuma/<slug>/<id>`) with infolist entries, long text entry, guest redirect, and 404 for missing records.

---

## 6. Laravel parity additions (current session)

Added framework layers, with tests still focused on the existing suite:

- **Localization**: `Translator` service (`src/framework/localization`), `src/lang/messages.lm` (en/fr), `@lang` directive, `LYVEL_LOCALE` / `LYVEL_FALLBACK_LOCALE`.
- **Blade directives**: `@auth`/`@guest`, `@can`, `@csrf`, `@switch`/`@case`/`@default`, `@push`/`@stack`.
- **HTTP**: `Response` status/content-type/cookie/redirect/no-content/download helpers, custom HTML error pages for 404/419 (JSON API responses stay JSON), configurable CORS and throttle middleware with rate-limit headers.
- **Database/ORM**: SQL grammar for sqlite/mysql/pgsql, schema alteration ops, migration batches with rollback, factories, Eloquent-style soft deletes/restore/force-delete and scoped queries, relationships (`has_many`, `has_one`, `belongs_to`, `belongs_to_many`, `attach`/`detach`).
- **Auth**: PBKDF2-style `s2$` password hashes with legacy `s1$` verification and rehash-on-login, registration/profile/account pages, MFA (time-based HMAC code), passkeys (HMAC challenge-response), SSO redirect/state/callback manager, memory and file session drivers, role/abilities on identities.
- **Route groups**: name prefixes and route options/any-method helper.

- **Zuma expansion**: multi-panel registry and routes (`/zuma/p/<panel>`), panel custom pages (`/zuma/pages/<slug>` and `/zuma/p/<panel>/pages/<slug>`), nested resources (`/zuma/<parent>/<id>/<child>`), column kinds (date/datetime/boolean/long/link/money), per-page pagination and per-table selector, column header actions, soft-delete trash views/restore/force-delete single and bulk flows, grouped form sections with checkbox/date/datetime/number/password/hidden fields and min/max/numeric/email/in rules, View-page relation managers, dashboard widgets, notifications with mark-read, tenant scoping, and per-panel theming.

Known limits: the database remains an in-memory structural store (drivers/DDL grammar are modelled, not connected to an external SQL server); MFA/passkeys use HMAC-SHA256 primitives because the Lymar stdlib lacks SHA1/ECDSA; SSO is a redirect/state manager with an optional token-check hook. Zuma panels share the resource registry and CRUD routes; nested resources and tenant scoping are enforced in the table/save engine. Notification read state is shared in memory per engine rather than stored per user.
