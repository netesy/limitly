# Lyvel / Lycan / Zuma — gap analysis against Laravel, Livewire, and Filament

This document lists only areas where Lyvel, Lycan, and Zuma still lag behind the
comparison targets. It is not a feature catalog. Where a feature is missing
entirely, it says No. Where a smaller version exists, it says Partial and explains
the remaining gap.

Targets:

- Laravel 12 — backend framework parity
- Livewire 3 — reactive server-side component model
- Filament 4 — admin panel parity for Zuma

---

## 1. Lyvel vs Laravel 12 — remaining gaps

### 1.1 Core architecture

| Area | Status | Remaining gap |
|---|---|---|
| Service container | No | Only bind/singleton/instance/has/make. No auto-wiring, contextual binding, tagging, rebinding, or container events. |
| Service providers | No | Composition root is hard-coded in `bootstrap/app.lm`. No register/boot or deferred providers. |
| Facades | No | Direct frame/service references only. |
| Configuration | Partial | One `AppConfig` frame reading env; no config files, config cache, or per-environment config trees. |
| Middleware | Partial | Global pipeline (CORS, throttle) plus named route middleware on the HTTP kernel exists, but there is still no per-route middleware list with params/priority and arbitrary middleware groups. |
| CSRF protection | Partial | Kernel checks CSRF on cookie-authenticated writes and `@csrf` exists in templates, but CSRF token generation/validation is not a standalone, configurable middleware contract. |
| Exception handling | No | Plain not_found/error responses only; no exception renderer, error pages, reportable exceptions, or logging hooks. |
| Logging | Partial | Text/JSON lines to file only; no channels, rotation, stack drivers, or full PSR-3 level set. |

### 1.2 Routing and HTTP

| Area | Status | Remaining gap |
|---|---|---|
| Route model binding | Partial | Explicit `router.bind(...)` only; no implicit type-hint binding from controller signatures. |
| Request | Partial | Query/JSON/form/multipart parsing, uploaded files, signed URL verification exist; no streaming/raw body helpers or request macros. |
| Response | Partial | HTML/JSON/text/redirect/download/cookie construction exists; no streams on Response. |
| Rate limiting | Partial | Global fixed-window limiter keyed by bearer token or anon exists; no per-route/route-group limits or sliding window. |
| CORS | Partial | Fixed `*` origin CORS middleware only; no configurable allowed origins/headers/methods. |
| HTTP/2/3 and WebSocket | Partial | Non-blocking HTTP/1.1 loop exists; H2/H3 polling support exists; WebSocket server exists but does not yet have wss, per-path routing, channel auth, keepalive, or event/queue-to-broadcast bridges. |

### 1.3 Database and ORM

| Area | Status | Remaining gap |
|---|---|---|
| Database drivers | No | In-memory table store only; `to_sql()` renders query strings. No SQLite/MySQL/PostgreSQL/SQL Server driver. |
| Migrations | Partial | Migrations are Lymar modules with `up/down` and CLI commands exist; alter table via add/drop column exists; no batching, foreign keys, or indexes. |
| Query builder | Partial | `where`, `select`, `order_by`, `limit`, `count`, `paginate`, CRUD exist; no joins, group/having, subqueries, raw expressions, unions, chunks, or upserts. |
| Eloquent models | Partial | Frame models with basic CRUD and `to_json` exist; no property casting, accessors/mutators, hidden/appends, mass assignment protection, observers, or model events. |
| Relationships | Partial | `has_many`/`belongs_to`/`has_one`/`belongs_to_many` helpers exist, including eager loading via `with_many`/`with_one`; no polymorphic/through relationships or lazy-loading prevention. |
| Transactions/locking | No | No transactional or locking support. |
| Soft deletes | Partial | Soft-delete, restore, force-delete, and scoped queries exist; no global scopes or observer hooks. |

### 1.4 Authentication, authorization, and security

| Area | Status | Remaining gap |
|---|---|---|
| Guards/providers | Partial | `AuthManager` with `SessionGuard`/`TokenGuard` and custom `RequestGuard` via `use()` exists; credential store is in-memory, not Eloquent providers. |
| Password hashing | Partial | Salted iterated SHA-256 only; no bcrypt/argon2. |
| Password reset/email verification | Partial | Broker logic and expiring tokens exist; no routes, mail delivery, or UI flows. |
| Authorization | Partial | Auth-required routes exist and Zuma has a start of per-resource policy support (including `@can` directives); still no general gate/policy system for arbitrary actions. |
| Session drivers | No | Sessions are in-memory per process; no database/redis persistence or cookie encryption by default. |
| Registration/profile/MFA/passkeys/SSO | Partial | Framework pieces exist; Zuma does not yet surface them as admin panel features. |

### 1.5 Caching, queues, events, mail, storage, scheduling

| Area | Status | Remaining gap |
|---|---|---|
| Cache | Partial | In-memory store with TTL, forget, flush, increment, logical clock exists; no tags, lock API, or file/database/redis drivers. |
| Queue | Partial | In-memory queue plus a durable file-backed queue (JSONL, worked by `artisan queue:work --file`) with pending/failed, max_tries, batch push, retry, prune, rate limiter exists; `work_batch_parallel` currently falls back to sequential `work_all`. No delays, chains, job middleware, or delayed/scheduled dispatch. |
| Events/listeners | Partial | Synchronous dispatcher and `EventListener` trait exist; no queued listeners, discovery, model events, or broadcasting. |
| Scheduler | Partial | Interval + 5-field cron, without_overlapping, on_one_server, email_output, fixed timezone offset exist; `schedule:run` evaluates logical clock; no daemon or sub-minute schedules. |
| Mail | Partial | Log driver and queue job exist; no SMTP/API transports, templates, attachments, or real delivery. |
| Notifications | Partial | Dashboard/mark-read notifications and optional DB-backed notifications via `use_database_notifications()` exist; no mail/database channels or queued delivery. |
| File storage | Partial | Local/in-memory storage with sanitized paths exists; no S3/FTP drivers, symbolic links, or `/storage` serving route. |

### 1.6 Console, testing, and ecosystem

| Area | Status | Remaining gap |
|---|---|---|
| Artisan CLI | Partial | Registry and commands exist; no interactive prompts or option parser. |
| Test helpers | Partial | In-process HTTP test helpers and body/status/DB assertions exist; no mocking/fakes, test database refresh, HTTP client tests, or browser tests. |
| Packages/ecosystem | No | No Sanctum, Passport, Horizon, Telescope, Pulse, Cashier, Scout, Socialite, Dusk, Octane, or any package manager. |

---

## 2. Lycan vs Livewire 3 — remaining gaps

### 2.2 Rendering and frontend integration

| Area | Status | Remaining gap |
|---|---|---|
| Templates | Partial | Custom `.lv` engine supports `{{ }}`, `{!! !!}`, and a set of directives; still not a full Blade-compatible template language. |
| Blade directives parity | Partial | `@auth`/`@guest`, `@can`, `@csrf`, `@switch`/`@case`, `@push`/`@stack`, `@lang`, `@empty`, and custom directive plugins via `view.directive(name, handler)` and `view.block_directive(name, handler)` exist; block directives (`@name ... @endname`) are now supported. |
| Stencil/asset pipeline | Partial | CSS/JS minifiers (`minify_css`, `minify_js`), served minified assets, and build manifest loading (`load_manifest`, `manifest_file`) exist; still no Vite dev server or HMR. |
| Inertia/Livewire starter kits | No | No Inertia, Livewire, or Flux starter kits. |

---

## 3. Zuma vs Filament 4 — remaining gaps

### 3.1 Resource and panel model

| Area | Status | Remaining gap |
|---|---|---|
| Resource definition | Partial | Resource contract with form/table/infolist schemas, actions, filters, relation managers, panels, custom pages, widgets, and themes exists, and the admin CSS has a system-preference dark mode; still no custom panel paths, branding/colors configuration, panel middleware, or panel auth config. |
| Authorization model | Partial | Zuma now has a start of per-resource policy support; still no general panel access gates or per-record abilities beyond the current policy-shaped hooks. |
| Multi-tenancy | Partial | Basic tenant scoping exists in the table/save engine; still no full panel tenancy configuration. |
| Theming/accessibility | Partial | CSS custom properties and a system-preference dark mode exist; still no user-toggled theme switch or i18n. |

### 3.2 Table

| Area | Status | Remaining gap |
|---|---|---|
| Table features | Partial | Reactive Lycan table with search, per-column search selector, sort, filters, pagination (first/prev/numbered pages/next/last), bulk selection, bulk delete/restore/force-delete, soft deletes, nested resources, and tenant scoping exists; table rendering now lives in shared `src/framework/lycan/render.lm` (`_render_table`, `_cell_html`, `_table_data`, `_table_action`, `_filter_and_sort`) called by Zuma from the Lycan module; still no reorderable or hideable columns. Duplicated helpers (`_esc`, `_row_cell`, `_is_truthy`, `_all_numeric`, `_badge_class`) were deduped: single source in `lycan/render.lm`, imported by `zuma/engine.lm`. |
| Filters | Partial | Select and ternary filters exist; still no query-builder filter forms. |
| Bulk actions | Partial | Built-in bulk delete/restore/force-delete exist and custom bulk actions support confirm and modal dialogs; still no form-driven custom bulk actions. |
| Actions | Partial | View, edit, delete, restore, force-delete, replicate (copies the row without its id), and custom button actions exist with confirm/modal support; still no built-in CSV/import/export endpoint (header actions dispatch an event only). |

### 3.3 Forms

| Area | Status | Remaining gap |
|---|---|---|
| Field coverage | Partial | Field types include text, email, number, date, datetime, password, textarea, select, multiselect, checkbox, hidden, boolean/toggle, file/image upload, rich text, tags, color picker, slider, code editor, key-value, toggle buttons, repeater, and builder; form sections support grid, split, tabs, and wizard layouts. Field-level error rendering and placeholder/help text exist. Form rendering now lives in shared `src/framework/lycan/render.lm` (`_render_form`, `_field_html`, `_section_fields_html`, `_field_opts`, `_render_repeater`); the pass-through `lycan-form` view component registration was dropped as dead (rendering goes through `_render_form` directly). Rich text field now renders a TipTap WYSIWYG editor (loaded from CDN via ESM, Livewire 4-style) syncing to a hidden textarea that round-trips via normal form POST, with a contenteditable toolbar fallback. Code editor field now renders a CodeMirror editor (loaded from CDN, with mode scripts and a theme) with syntax highlighting and line numbers, syncing to its textarea. Still no custom field registry. |
| Repeater form fields | Partial | Form repeater and builder fields exist with add/remove rows, initial JSON data, and hidden JSON state synced by client JS; the builder shares the repeater UI and has no per-block type switching. |
| Validation | Partial | Unique/exists DB rules, regex, numeric ranges, date format, date comparison (`date_after`/`date_before`), and field-level errors exist; `file_size`/`file_types` rule helpers exist in the schema, but Zuma form fields do not inspect uploaded file bytes yet. |

### 3.4 Infolists and view pages

| Area | Status | Remaining gap |
|---|---|---|
| Infolist coverage | Partial | Text, badge, long, date, datetime, boolean, toggle, link, money, rich text, images, repeaters, collapsible sections, and relationship-resolved entries exist. Read-only rendering now lives in shared `src/framework/lycan/render.lm` (`_infolist_row`, `_render_infolist`, `_relation_value`, `resolve_relation`); the pass-through `lycan-infolist` view component registration was dropped as dead (rendering goes through `_render_infolist` directly). It is still server-built HTML, not yet a schema-driven Lycan component. |
| Relation resolution | Partial | View-page relation managers and column/infolist relation resolution exist; still only the current FK-style resolution is supported, not arbitrary relationship navigation. |

### 3.5 Global search, dashboard, custom pages

| Area | Status | Remaining gap |
|---|---|---|
| Global search | Partial | `/zuma/global-search` endpoint exists and returns JSON results across registered resources and searchable columns. |
| Dashboard | Partial | Resource count cards, widgets, sub-navigation breadcrumbs, and panel system exist; still no charts or advanced widgets. |
| Custom pages | Partial | View-template-driven and raw HTML custom pages with subnav breadcrumb support exist; still no dynamic page builder. |

### 3.6 Extensibility

| Area | Status | Remaining gap |
|---|---|---|
| Plugin system | Partial | Lymar-native plugin registry with `PluginEntry` and `PluginContext` exists; blog plugin compiles. Runtime plugin dispatch is defined but not yet wired as a complete app-level plugin lifecycle in the bootstrap, and the cross-module function reference typing limitation is tracked in bugs.md. |
| Dynamic field/column registry | No | No runtime custom field/column registry. |
