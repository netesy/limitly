# Lyvel Agent Guide

Lyvel is a Lymar-native web framework. It keeps Laravel-style developer experience where that fits Lymar, and it moves toward Symfony-style architecture only where Lymar's type system and runtime support it.

## Direction

- Keep the good DX: Artisan commands, route helpers, templates, model helpers, and tests.
- Prefer static types over runtime magic.
- Prefer frames, traits, mixins, and embed over large base classes.
- Prefer enums and `match` over string or integer constants.
- Prefer fallible types (`T?Error`) over sentinel return values.
- Prefer staged compile-time work for static data, templates, and route tables.
- Prefer module boundaries over transitive re-exports.

## Transitions

| From | To |
|---|---|
| Hard-coded bootstrap | Trait-based service providers with `register` and `boot` |
| One config frame | Config files plus a compiled config cache |
| Global middleware | A typed middleware pipeline with groups, params, and priority |
| Plain error responses | An exception renderer trait |
| In-memory stores | Driver frames behind traits |
| String constants | Enums dispatched with `match` |
| C-style loops | `iter` |
| Runtime registries | Compile-time or typed registries |
| God objects | Small frames composed with `embed` and mixins |

## Lymar-Fit Features to Build

- Service providers as frames implementing a `ServiceProvider` trait.
- Typed middleware as frames implementing a `Middleware` trait.
- Driver frames for database, cache, queue, mail, and storage.
- Auth guards and policies as frames.
- Enum-based states, roles, methods, and cache drivers.
- Fallible database, mail, queue, and storage operations.
- Staged compile-time templates and static UI trees.
- Concurrency primitives for workers, queues, schedulers, and websockets.
- FFI-backed database drivers and crypto helpers.
- Test fakes through traits.

## Avoid

- Facades and global static state.
- Reflection-based dependency injection.
- Runtime field or column registries.
- Magic integer constants.
- Overuse of `any`.
- Large monolithic frames.

## Lycan and Zuma Status

`track.md` is the source of truth for remaining gaps.

Current counts in `track.md`:

- `Partial`: 46
- `No`: 10
- No completed items are listed there.

Many Lycan and Zuma changes are started but not complete. The main remaining gaps are:

- Lycan: Blade parity, Vite or HMR, and starter kits.
- Zuma: panel config, general authorization gates, advanced table columns, custom field registry, charts, and plugin lifecycle wiring.

## Rule for New Work

Before adding a feature, check that it strengthens Lymar's strengths. If it needs runtime magic, global state, or reflection, redesign it as a typed frame, trait, enum, or staged compile-time value.