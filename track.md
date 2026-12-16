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
| Response | Partial | HTML/JSON/text/redirect-like construction via headers exists; no file downloads, streams, or cookie helpers on Response. |
| Form Request | Partial | `FormRequest` exists; `messages()` is not consumed by the validator. |
| Rate limiting | Partial | Global fixed-window limiter keyed by bearer token or anon exists; no per-route/route-group limits or sliding window. |
| CORS | Partial | Fixed `*` origin CORS middleware only; no configurable allowed origins/headers/methods. |
| HTTP/2/3 and WebSocket | Partial | Non-blocking HTTP/1.1 loop exists; H2/H3 polling support exists; WebSocket server exists but does not yet have wss, per-path routing, channel auth, keepalive, or event/queue-to-broadcast bridges. |

### 1.3 Database and ORM

| Area | Status | Remaining gap |
|---|---|---|
| Database drivers | No | In-memory table store only; `to_sql()` renders query strings. No SQLite/MySQL/PostgreSQL/SQL Server driver. |
| Migrations | Partial | Migrations are Lymar modules with `up/down` and CLI commands exist; no batching, alter table, foreign keys, or indexes. |
| Query builder | Partial | `where`, `select`, `order_by`, `limit`, `count`, `paginate`, CRUD exist; no joins, group/having, subqueries, raw expressions, unions, chunks, or upserts. |
| Eloquent models | Partial | Frame models with basic CRUD and `to_json` exist; no property casting, accessors/mutators, hidden/appends, mass assignment protection, observers, or model events. |
| Relationships | Partial | `has_many`/`belongs_to`/`has_one`/`belongs_to_many` helpers exist; no polymorphic/through relationships, eager loading, or lazy-loading prevention. |
| Transactions/locking | No | No transactional or locking support. |
| Soft deletes | Partial | Soft-delete, restore, force-delete, and scoped queries exist; no global scopes or observer hooks. |

### 1.4 Authentication, authorization, and security

| Area | Status | Remaining gap |
|---|---|---|
| Guards/providers | Partial | `AuthManager` with `SessionGuard`/`TokenGuard` and custom `RequestGuard` via `use()` exists; credential store is in-memory, not Eloquent providers. |
| Password hashing | Partial | Salted iterated SHA-256 only; no bcrypt/argon2. |
| Password reset/email verification | Partial | Broker logic and expiring tokens exist; no routes, mail delivery, or UI flows. |
| Authorization | Partial | Auth-required routes exist and Zuma has a start of per-resource policy support, but there is still no general gate/policy system for arbitrary actions or `@can`-style template directives. |
| Session drivers | No | Sessions are in-memory per process; no database/redis persistence or cookie encryption by default. |
| Registration/profile/MFA/passkeys/SSO | Partial | Framework pieces exist; Zuma does not yet surface them as admin panel features. |

### 1.5 Caching, queues, events, mail, storage, scheduling

| Area | Status | Remaining gap |
|---|---|---|
| Cache | Partial | In-memory store with TTL, forget, flush, logical clock exists; no tags, lock API, increment, or file/database/redis drivers. |
| Queue | Partial | In-memory queue with pending/failed, max_tries, batch push, retry, prune, rate limiter exists; `work_batch_parallel` currently falls back to sequential `work_all`. No drivers, delays, chains, job middleware, or delayed/scheduled dispatch. |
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

### 2.1 Component model

| Area | Status | Remaining gap |
|---|---|---|
| Reactive components | Partial | Server-rendered reactive components with snapshot + action cycle exist; still no class-based components or auto-discovery. |
| Snapshot integrity | Partial | Snapshot integrity moved to HMAC-SHA256, which fixes the old FNV-1a weakness; still not a full cryptographic signing scheme for all client payloads. |
| State types | Partial | Snapshot state is `{str: str}`; nested arrays/objects are not first-class in the snapshot state map. |
| Model binding | Partial | `lycan:model` and `lycan:model.live` exist; no debounce and no loading/disabled state. |
| Lifecycle hooks | No | No mount/hydrate/after/before component lifecycle hooks beyond the current action/compute/data hooks. |
| File uploads | Partial | Upload handling exists; still no size/type validation and uploaded content is stored as text. |
| Actions | Partial | Server actions exist; no action MODALS, confirmed actions beyond simple confirm, or action return routing beyond snapshot refresh. |

### 2.2 Rendering and frontend integration

| Area | Status | Remaining gap |
|---|---|---|
| Templates | Partial | Custom `.lv` engine supports `{{ }}`, `{!! !!}`, and a set of directives; still not a full Blade-compatible template language. |
| Blade directives parity | Partial | Some `@auth`/`@guest`, `@can`, `@csrf`, `@switch`/`@case`, `@push`/`@stack`, `@lang`, `@empty` exist; still no arbitrary directive plugins. |
| Stencil/asset pipeline | No | No Vite/HMR/minifier/manifest; assets are registered with content-hash query params or a global version. |
| Inertia/Livewire starter kits | No | No Inertia, Livewire, or Flux starter kits. |

---

## 3. Zuma vs Filament 4 — remaining gaps

### 3.1 Resource and panel model

| Area | Status | Remaining gap |
|---|---|---|
| Resource definition | Partial | Resource contract with form/table/infolist schemas, actions, filters, relation managers, panels, custom pages, widgets, and themes exists; still no custom panel paths, branding/colors, dark mode, panel middleware, or panel auth config. |
| Authorization model | Partial | Zuma now has a start of per-resource policy support; still no general panel access gates or per-record abilities beyond the current policy-shaped hooks. |
| Multi-tenancy | Partial | Basic tenant scoping exists in the table/save engine; still no full panel tenancy configuration. |
| Theming/accessibility | Partial | Fixed light theme baseline with CSS custom properties exists; still no dark mode or i18n. |

### 3.2 Table

| Area | Status | Remaining gap |
|---|---|---|
| Table features | Partial | Reactive Lycan table with search, sort, pagination, filters, bulk selection, bulk delete/restore/force-delete, soft deletes, nested resources, and tenant scoping exists; still no configurable per-column search controls and no full pagination options. |
| Filters | Partial | Select and ternary filters exist; still no query-builder filter forms. |
| Bulk actions | Partial | Built-in bulk delete/restore/force-delete exist; still no modal-driven custom bulk actions. |
| Actions | Partial | View, edit, delete, restore, force-delete, and custom button actions exist; still no import/export or replicate action types. |

### 3.3 Forms

| Area | Status | Remaining gap |
|---|---|---|
| Field coverage | Partial | Many field types exist: text, email, number, date, datetime, password, textarea, select, multiselect, checkbox, hidden, boolean/toggle, file/image upload, rich text, tags, color picker, slider, code editor, and key-value fields; field-level error rendering exists. Still missing: repeater, builder, toggle buttons, tabs, wizards, grids, split layouts. |
| Relationship form fields | No | No select/checkbox lists for has_many/belongs_to relationship selection in forms. |
| Repeater form fields | No | Infolist repeater entries exist; form repeater fields do not. |
| Validation | Partial | Unique/exists DB rules and field-level errors exist; still missing regex/date comparison/file size/type validation rules. |

### 3.4 Infolists and view pages

| Area | Status | Remaining gap |
|---|---|---|
| Infolist coverage | Partial | Text, badge, long, date, datetime, boolean, toggle, link, money, rich text, images, repeaters, collapsible sections, and relationship-resolved entries exist. |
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
| Plugin system | Partial | Lymar-native plugin registry with `PluginEntry` and `PluginContext` exists; blog plugin compiles; generated registry now calls manifest/register/boot first and stores them in typed locals before constructing `PluginEntry`. Runtime plugin dispatch is defined but not yet wired as a complete app-level plugin lifecycle in the bootstrap, and the cross-module function reference typing limitation is still tracked in bugs.md. |
| Dynamic field/column registry | No | No runtime custom field/column registry. |

---

## 4. How the registry was fixed for this session

The failing module was `src/plugins/registry.lm`. The error was:

- `Unknown expression type`
- `Failed to type check module: src.plugins.registry`

The plugin system stores three entry functions on each `PluginEntry`:

- `manifest_fn: (fn(): PluginManifest)`
- `register_fn: (fn(): nil)`
- `boot_fn: (fn(): nil)`

The registry was failing when `PluginEntry(...)` was constructed directly from cross-module `pub fn` references. The current workaround that compiles is:

1. Import the plugin module, for example `import blog_plugin as _p0;`
2. Call each entry function first and store it in a typed local
3. Construct `PluginEntry` from the locals

The current generated `entries()` now reads:

```lm
pub fn entries(): [PluginEntry] {
    var m: PluginManifest = _p0.manifest();
    var r: nil = _p0.register();
    var b: nil = _p0.boot();
    return [
        PluginEntry("blog", "1.0.0", ["views", "events", "console"], "./../plugins/blog/resources/views", "", "", m, r, b),
    ] as [PluginEntry];
}
```

This is what `examples/lyvel/src/plugins/registry.lm` now contains, and it is what
`PluginManager` consumes in `manager.lm`.

---

## 5. Current known compiler limitation

The workaround above makes the registry compile on the current compiler. The underlying
limitation is still in the Lymar compiler:

- Cross-module `pub fn` references are not accepted as typed function values in
  constructor and typed-field positions.
- Changing `PluginEntry` function fields to `any` was also tried, but that broke
  `manager.lm` field access.

That limitation is now tracked as `bugs.md` item 11.
