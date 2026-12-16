# Lyvel Plugin System

Lyvel plugins are **Lyra packages** with a `lyvel` section in `lymar.nol`.
The framework reads manifests and
the lockfile itself using `std.nol`, and plugin code resolves through the
same include-dir mechanism every other dependency uses. Both `lymar run`
(interpreted) and `lymar build` (AOT) support plugins identically.

The design is deliberately framework-agnostic at the Lyra layer: Lyra
treats the `lyvel:` section as opaque data. Any Lymar framework can adopt
the same pattern with its own section name (`myfw:`) and parse it in its
own bootstrap.

---

## 1. Plugin package layout

```
plugins/blog/                     # or vendor/blog after `lyra add`
  lymar.nol                       # manifest (Lyra + lyvel sections)
  src/
    blog_plugin.lm                # entry module: manifest/register/boot
    models/post.lm                # optional Lymar modules
  resources/
    views/                        # .lv templates → namespace blog::
    assets/                       # css/js → served at /plugins/blog/
  database/
    migrations/                   # auto-discovered, separately tracked
```

## 2. Manifest — `lymar.nol`

```nol
package: {
  name: "blog",
  version: "1.0.0",
  kind: "lyvel-plugin"            # informational; lyvel filters on the lyvel: section
}

dependencies: {
  lyvel: "^1.0",
  lyvel-zuma: { path: "../lyvel-zuma", optional: true }
}

lyvel: {
  entry: "src/blog_plugin.lm",    # entry module (module name = file basename)
  capabilities: ["db", "zuma", "lycan", "mail", "queue"],
  views: "resources/views",       # optional → blog:: namespace
  assets: "resources/assets",     # optional → /plugins/blog/
  migrations: "database/migrations"  # optional → auto-run
}
```

### Capability map

`capabilities` declares what the plugin may request. It is a **declaration
and audit surface, not a sandbox**: within granted capabilities the plugin
gets full access to the real framework objects (`ctx.db()`, `ctx.gate()`,
…). Accessing a subsystem that was not declared fails at boot with a clear
error naming the missing capability.

Known capabilities (v1): `routes`, `views`, `lycan`, `zuma`, `assets`,
`gate`, `events`, `db`, `config`, `middleware`, `schedule`, `queue`, `mail`,
`console`, `migrations`.

## 3. Plugin entry module

Every plugin entry module exposes three functions:

```lymar
// plugins/blog/src/blog_plugin.lm
import src.framework.plugins show PluginContext, PluginManifest;

pub fn manifest(): PluginManifest {
    return PluginManifest("blog", "1.0.0")
        .provides("blog.posts", "1.0");
}

pub fn register(ctx: PluginContext): nil {
    // Bindings, routes, singletons — same semantics as Laravel providers.
    ctx.routes().group("/blog", false, "blog.", blog_routes);
    ctx.views().add_namespace("blog", plugin_view_path());
    ctx.lycan().register_component("blog-composer", "blog::composer", {...});
    ctx.zuma().register_panel(
        Panel("blog").title("Blog").add_resource(BlogPostResource())
    );
    ctx.commands().register(BlogMigrateCommand());
    ctx.gate().policy("blog.posts", BlogPostPolicy());
}

pub fn boot(ctx: PluginContext): nil {
    // Runs after ALL plugins have registered — cross-plugin wiring,
    // event subscribers, route-model binders.
    ctx.events().listen("user.registered", on_user_registered);
}
```

### register() / boot() lifecycle

Mirrors Laravel service providers and Filament panel plugins:

1. **discover** — `PluginManager` reads `lymar.lock`, finds packages with a
   `lyvel:` section, resolves each `entry` module.
2. **register** — every plugin's `register(ctx)` runs. Bindings, routes,
   and singletons are declared; nothing cross-plugin executes yet.
3. **boot** — every plugin's `boot(ctx)` runs. Safe to reference other
   plugins' bindings because all `register` calls completed.

## 4. `PluginContext` — the plugin-facing facade

One frame wrapping the application kernel. Accessors are gated by the
plugin's declared capabilities:

```lymar
frame PluginContext {
    pub fn routes(): Router;
    pub fn views(): ViewEngine;
    pub fn lycan(): LycanEngine;
    pub fn zuma(): ZumaEngine;
    pub fn assets(): AssetManager;
    pub fn gate(): PolicyMap;
    pub fn events(): EventDispatcher;
    pub fn db(): Database;
    pub fn config(): ConfigStore;
    pub fn middleware(): MiddlewareRegistry;
    pub fn schedule(): Scheduler;
    pub fn queue(): Queue;
    pub fn mail(): Mailer;
    pub fn console(): Artisan;
    pub fn bind<T>(name: str, factory: fn(): T): nil;
}
```

Plugins never reach into framework internals — the context is the only
surface. `ctx.config()` is auto-namespaced: `ctx.config().set("per_page", 20)`
lands at `plugins.blog.per_page`.

## 5. Discovery & the generated registry

Lymar imports are compile-time and flat (a dep's `src/` dir is an include
dir; module names are file basenames). There is no runtime module loading,
so plugin entry points must be reachable via static `import` statements.

`PluginManager` solves this with a **generated registry** produced by a
pure-Lymar codegen step — `lyvel plugin:sync` (a console command in the
framework, not in Lyra):

1. Reads `lymar.lock` (`packages: [...]`) via `std.nol`.
2. For each package, reads its `lymar.nol` via `std.nol`; keeps those with
   a `lyvel:` section.
3. Emits `src/plugins/registry.lm`:

```lymar
// GENERATED by `lyvel plugin:sync` — do not edit.
import blog_plugin as _p_blog;
import shop_plugin as _p_shop;

pub fn entries(): [PluginEntry] {
    return [
        PluginEntry("blog", "1.0.0", _p_blog.manifest, _p_blog.register, _p_blog.boot, ["db", "zuma"]),
        PluginEntry("shop", "2.1.0", _p_shop.manifest, _p_shop.register, _p_shop.boot, ["db", "queue"]),
    ];
}
```

`PluginEntry` is a small frame holding the plugin name, version, the three
entry functions as `fn` values, and the capability list. Module-qualified
fn values are supported (`mod.fn` lowers to a callable reference), so the
table is fully typed — no `any`.

4. `registry.lm` is committed to the repo (like a lockfile artifact), so
   `lymar build` works without re-running sync. Workflow:

   ```
   lyra add blog            # resolves + writes lymar.lock
   lyvel plugin:sync        # regenerates src/plugins/registry.lm
   lymar build src/main.lm  # or lymar run src/main.lm
   ```

### Why codegen instead of Lyra changes

- Lyra stays a generic package manager: it resolves, vendors, signs, and
  audits packages without knowing what a "plugin" is.
- Any Lymar framework can adopt the pattern: define a `<fw>:` nol section,
  write its own sync command + registry generator, parse with `std.nol`.
- The generated file is ordinary Lymar — inspectable, diffable, compilable
  in both modes.

## 6. Namespacing & isolation conventions

| Resource | Convention |
|---|---|
| Views | `blog::post.show` → `<pkg>/resources/views/post/show.lv` |
| Lycan components | auto-prefixed `<pkg>:<name>` to prevent collisions |
| Assets | served only under `/plugins/<pkg>/` |
| Config | `plugins.<pkg>.<key>` via `ctx.config()` |
| Migrations | tracked in a separate `plugin_migrations` table; `migrate:rollback` never touches app tables |
| Policies | `ctx.gate().policy()` feeds the shared `PolicyMap` — `@can`/`@cannot` work inside plugin views for free |
| Routes | whatever the plugin registers; name prefix recommended (`blog.`) |

## 7. Distribution

- `lyra add blog` / `lyra install <tarball>` / git deps — all existing Lyra.
- `lyra publish` + central index (`lymarlang/index`) for public plugins.
- `lyra sign` / `verify` / `audit` / `sbom` give supply-chain integrity and
  a capability report per plugin for security review.
- `lyra vendor` produces a stable `vendor/<name>` tree the sync command scans.

## 8. Implementation checklist (lyvel-side only)

1. `src/framework/plugins/plugin.lm` — `PluginManifest`, `PluginEntry`,
   `PluginContext` (capability-gated accessors over kernel/app).
2. `src/framework/plugins/manager.lm` — `PluginManager`: discover from
   `lymar.lock` + package `lymar.nol` files via `std.nol`, run
   register→boot, enforce capabilities.
3. `plugin:sync` console command — generates `src/plugins/registry.lm`.
4. Bootstrap wiring — construct `PluginManager` after `Application`, before
   route registration; call `discover`/`register_all`/`boot_all`.
5. Convention glue — view namespace resolver, `/plugins/<pkg>/` asset route,
   plugin migration runner.
6. Docs — plugin authoring guide + `lymar.nol` `lyvel:` section reference.

No Lyra C++ changes. No compiler changes. Plugins are ordinary Lymar
packages that happen to carry a `lyvel:` manifest section.
