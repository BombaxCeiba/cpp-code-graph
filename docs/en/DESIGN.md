# cpp-code-graph v1 — Architecture and Design

cpp-code-graph (executable `ccg.exe`) parses a C++ codebase through libclang,
extracts a semantic graph (symbols + edges), stores it economically in SQLite,
and answers code-intelligence queries from the command line. v1 targets a
reference corpus of similar scale (about 660 TUs, same clang64 toolchain)
with full-fidelity parsing and storage economy as first-class requirements.

Scope of v1: index, query, context, callers, callees, impact, trace, stats.
Schema v11 adds static virtual-dispatch inference (`cg.analysis`): interface
pointer/reference calls are resolved to concrete implementations when local
type evidence supports it, and downgraded honestly (candidate set +
confidence + fallback) when it does not. Query commands use that evidence by
default (precise mode): confidence >= 0.7 evidence (1.0 / 0.7) replaces the
override-family over-approximation at the call site; 0.4 weak inference and
0.0 markers are not evidence, and results without proven evidence are
labelled family estimates. Query commands also consume two resolved edge
classes: exact-tier indirect calls (`indirect_calls`, confidence 0.8) are
first-class inferred call relations in the six query commands and the
hook-reused summaries; multi-target candidates (confidence 0.7) are
disclosed only as downgraded entries under `--dispatch-fallback` and never
enter risk scores or direct counts; callback registration and handoff clues
(`callback_reg`) are not call relations and appear only as their own group in
`context` and in the zero-caller hint. `--no-dispatch` is the byte-identical
static upper-bound view that consumes neither `virtual_dispatch` nor
`indirect_calls` edges.
Out of scope (recorded for later, do not build): FTS/process/community
overlays, PDG/taint, detect-changes, incremental watch mode, MCP/serve.

## 1. Module DAG and layering

100% named modules, C++23, `import std;` everywhere. Every project source file
is a module unit with extension `.ixx`. Third-party headers appear ONLY inside
global module fragments (GMF), each owned by exactly one module (single-owner
rule, see §10). A header that contains only macros and no declarations is not
bound by this rule: macros cannot be exported across modules, so every unit
that uses one includes it in its own global module fragment without creating
duplicate declarations; the name-tag macro header
`sqlpp23/core/name/create_name_tag.h` currently appears in the global module
fragments of the four `cg.db.tables` submodules and of `cg.msbuild.tables`.
Module interfaces stay small; the bulk lives in small
dotted-name submodules under each umbrella (former partitions; the
dotted-name module refactor dissolved the partition syntax).

```
                 app.main  (src/app/main.ixx, export main)
                     |
                  cg.cli  (src/cli/cli.ixx)
                 /     \
           cg.graph    cg.db* (sqlpp23/sqlite3 imported directly, see below)
          /   |    \
   cg.extract cg.db cg.util
        |
    cg.clang  (libclang only via cg.clang)
        |
    cg.util   (yyjson only via cg.util.json)
```
Strict layering: a module may import only modules in layers strictly below it
in the table. No cycles; the build system enforces it de facto because module
BMIs encode the import graph.

The two sqlpp23 modules (`sqlpp23.core`, `sqlpp23.sqlite3`) have no wrapper;
the units that use them import them directly: in the database layer the four
`cg.db.tables` submodules, the facade of the `cg.db.store` family and its six
submodules `cg.db.store.statements`, `.core`, `.base`, `.payload`, `.typehints`
and `.lease`, the five `cg.db.query` submodules
and `cg.db.hookjournal.connection`; in the `cg.msbuild` layer
`cg.msbuild.tables`, `cg.msbuild.wrap` and `cg.msbuild.pipeline.wraplog`;
plus `cg.analysis.external` (one delete statement on the connection) and six
test units, `tests/handle.test.ixx`, `tests/schema-mirror.test.ixx`,
`tests/hookjournal.test.ixx`, `tests/hookjournal.raw.ixx` (the raw-connection
helpers shared by the hook-journal test program and the lookup test program)
and the two test units of `cg_test_hook_lookup` (`hook.lookup.test.ixx`,
`hook.lookup.journal.test.ixx`) (they import `sqlpp23.sqlite3` only, for its
connection classes). `sqlite3.h` is included in the global module fragments of
the six `cg.db.store` family units `cg.db.store.statements`, `.core`, `.base`,
`.symbols`, `.sidecaches` and `.lease` plus the four units `cg.db.native`,
`cg.db.hookjournal.connection`, `cg.msbuild.wrap`
and `cg.msbuild.pipeline.wraplog` — ten units in all (and of the handle,
schema-mirror, hookjournal, hookjournal.raw and hook.lookup.journal test units
and the plain-C smoke test `sqlite_smoke.c`).

| Module | File(s) | Imports (project) | GMF third-party includes | Responsibility |
|---|---|---|---|---|
| `cg.util` | `src/util/util.ixx` (+ `cg.util.json` = `src/util/util.json.ixx`, `cg.util.platform` = `src/util/util.platform.ixx` (aggregation shell; re-exports the six submodules `cg.util.platform.process`, `.environment`, `.cpu`, `.file`, `.exec` and `.childrun`, files `src/util/util.platform.<suffix>.ixx`), `cg.util.handle` = `src/util/util.handle.ixx`, `cg.util.ownedptr` = `src/util/util.ownedptr.ixx`, `cg.util.xxhash` = `src/util/util.xxhash.ixx`, re-exported by the umbrella; plus `cg.util.cpplex` = `src/util/util.cpplex.ixx`, not re-exported by the umbrella) | `cg.util.xxhash` | `cpp_yyjson.hpp` (in `cg.util.json` only, with the assert shim of §10.2); platform headers (`io.h`/`windows.h`/`objbase.h` or `unistd.h`/`dirent.h`/`dlfcn.h`/`sys/mman.h`; in the units of the wrapper-unit list, plus a few units that make system calls involving no resource) | version string; signature hash `sig_hash_of` (xxh3 through `cg.util.xxhash`); qualified-name split/join; path normalization (forward slashes, lowercase drive); `PathCaseCache` + on-disk case re-spelling; in-memory `Interner` cache; the container aliases for string-keyed hash tables and their hasher `string_hash` (xxh3); `cg.util.cpplex`: a light C++ lexical tokenizer and normalizer — it cuts the text of a type or of template arguments into preprocessing tokens joined by single spaces, keeping literals (encoding prefixes and raw strings included), preprocessing numbers and multi-character operator boundaries intact, shared by the dependent-type fallback text of signature identity and by the query surface's instantiation matching; minimal JSON read/write facade over yyjson-cpp; owning handles and deleters of `cg.util.handle`, the owning pointer with a deleter of `cg.util.ownedptr`, console-vs-pipe stdin probe of `cg.util.platform` (the list of units that take or release OS resources directly is in “C-interface resources: ownership rule and wrapper units” below) |
| `cg.util.xxhash` | `src/util/util.xxhash.ixx` (re-exported by the umbrella `cg.util`) | — | `xxhash.h` (in `cg.util.xxhash` only) | the only facade over the xxHash release: two one-shot xxh3 functions (64-bit and 128-bit, seed always zero; the 64-bit one also has an overload taking text directly, whose result is the hash value type) plus one seeded 64-bit one-shot function reserved for the analysis snapshot's whole-file digest, whose seed comes from the program identity string. The signature hash, the hasher of the string-keyed hash tables, type-set segments and the string fields of composite keys all go through the seed-zero functions |
| `cg.util.pcre2`, `cg.util.regex` | `src/util/util.pcre2.ixx`, `src/util/util.regex.ixx` (not re-exported by the umbrella `cg.util`) | `cg.util.regex` imports `cg.util.pcre2` | `pcre2.h` (in `cg.util.pcre2` only, 8-bit code unit width) | `cg.util.pcre2` is a pure re-export of the PCRE2 C interface (functions, opaque types, option and return-value constants; no wrapper class, no implementation); `cg.util.regex` is the matching layer of the hook's restricted regex path: one compiled pattern owning the match data block and match context, three queries (full-name matching through the start and end anchoring options, partial matching without option bits, and whether the pattern matches the empty string — one partial-match probe on an empty subject), an explicit per-match step limit, and a three-way outcome (hit / miss / aborted; the scan layer treats the last as a miss, counts it, and hands the count to the exits for disclosure) |
| `cg.cli.scan.names` | `src/cli/cli.scan.names.ixx` (not re-exported by the umbrella `cg.cli`) | `cg.util.regex`, `cg.db.schema`, `cg.db.store`, `cg.db.query.dumpkeys`; `cg.cli.hook.pretooluse` imports it | — | symbol-name-table scan of the hook's restricted regex path: materializes names segment by segment and matches each one, first with full-match semantics, then — when nothing matched and the pattern cannot match the empty string — again with partial-match semantics; returns the matched names and the number of names cut off by the step limit (those of the pass that produced the hits); the deadline probes between segments and inside the loop are callables injected by the caller, and a triggered probe abandons the whole query. Reads no environment variable, no clock, and decides nothing about the exits after a hit |
| `cg.cli.lookup.name` | `src/cli/cli.lookup.name.ixx` (not re-exported by the umbrella `cg.cli`) | imports the standard library only; `cg.cli.hook.pretooluse` imports it | — | two shape decisions the hook's lookup path makes about a symbol name: where the qualified chain is split (the last double colon outside angle brackets — a double colon inside template arguments is not a separator) and whether the name resolves again when re-queried verbatim as a pattern (a bare identifier is not bound by the length limit; any other shape must stay within the pattern length limit, carry no regex metacharacter or control character, and have no double colon outside angle brackets; noise words are excluded by the caller against its word list). Pure string logic, touches no database |
| `cg.cli.render.disclose` | `src/cli/cli.render.disclose.ixx` (not re-exported by the umbrella `cg.cli`) | `cg.util`; `cg.cli.hook.inject`, `cg.cli.hook.digest` and `cg.cli.hook.pretooluse` import it | — | pure string assembly for the hook's injected text: the UTF-8 sequence safe prefix under a byte cap, display clipping, the budget fuse, the graded over-limit envelope (hit total, the lexicographically smallest re-queryable names, one narrowing hint, and the undetermined count right after the total when non-zero), the step-limit disclosure line, and its budgeted attachment behind a body. Touches no database and no deadline probe |
| `cg.cli.hook.lookup` | `src/cli/cli.hook.lookup.ixx` (not re-exported by the umbrella `cg.cli`) | `cg.util`, `cg.util.cstd`, `cg.db.hookjournal`, `cg.cli.layout`; `cg.cli.hook.childproc`, `cg.cli.hook.inject`, `cg.cli.hook.commands`, `cg.cli.hook.posttooluse` and `cg.cli.hook.pretooluse` import it | — | the launcher-plus-worker protocol of the pre-tool hook's restricted regex lookup: the launcher (write the ticket, spawn, wait with a limit, claim or detach), the worker's protocol (read the ticket, compute the text, write the record or delete the ticket), the post-tool hook's record branch (claim, inject, bounded polling), the fake-worker test seam, and the environment reads of the switch and the time limits. Computing the text and emitting it are handed in as callables; the unit does not import `cg.cli.hook` |
| `cg.db` | `src/db/db.ixx` + `cg.db.schema` (`db.schema.ixx`), `cg.db.store` (`db.store.ixx`, an aggregation shell: the facade `GraphStore` is the top of a public inheritance chain and keeps only its two members, raw SQL execution and the connection seam; it `export import`s the lease layer and thereby the whole chain. Below it twelve submodules `cg.db.store.statements`, `.core`, `.base`, `.files`, `.symbols`, `.typehints`, `.unresolved`, `.payload`, `.callback`, `.contrib`, `.sidecaches` and `.lease`, files `src/db/db.store.<suffix>.ixx`; there is also `cg.db.schema.side` (`db.schema.side.ixx`, the row types of the three template-instantiation side tables, of `unresolved_calls` and of the callback handoff fact table, re-exported through the store's unresolved-calls layer); the chain head `GraphStoreBase` holds the data members and the transaction guard `Tx`, every other layer is one unit holding member functions only and inheriting the layer below, and `GraphStore` is the only class name visible from outside), `cg.db.query` (`db.query.ixx`); plus `cg.db.native` (`db.native.ixx`), `cg.db.hookjournal` (`db.hookjournal.ixx`) and its connection layer `cg.db.hookjournal.connection` (`db.hookjournal.connection.ixx`), none of them re-exported by the umbrella `cg.db` | — | `sqlite3.h` | SQLite via sqlpp23: open/PRAGMAs/DDL, string interning table, upserts (files/symbols/edges/includes/imports), per-file purge, all lookups and traversal-shaped queries, stats. `cg.db.native` is the owning wrapper over the raw SQLite interface (`NativeStatement`, `NativeText`, `exec_native`): the bootstrap steps of the capture database go through its statement objects and execution helper, while the three bypass tables of the graph store hold their statements with the graph store's own owning pointers and take only the owner of library-allocated text from here. `cg.db.hookjournal` is the store of the hook digest backlog, a discardable side database beside the main one (if it breaks or is lost, one round of conclusions is lost and nothing in the index is touched): the actions on it — recording, claiming (at most once, only rows inside the bound taken at entry), releasing, aging and delivery counting; `cg.db.hookjournal.connection` owns its connection: three open modes (read-write without create, for the paths that must not create it — the flush entry and its deletion of its own claimed rows after sending, the status command, the worker reading its ticket, and the post-tool hook's record branch; read-write with create and a corrupt database deleted and rebuilt, for the record write and the delivery record; read-write with create but a corrupt database reported as is, for the launcher's ticket write), the structure-version check and rebuild, the transaction guard, and the lazy preparation and shared running of statements. Neither depends on the graph store unit. Knows nothing of libclang |
| `cg.db.tables` | `src/db/db.tables.ixx` (entry point; declares nothing itself and only re-exports the four submodules below; not re-exported by the umbrella `cg.db`) + `cg.db.tables.core` (`db.tables.core.ixx`), `cg.db.tables.graph` (`db.tables.graph.ixx`), `cg.db.tables.sites` (`db.tables.sites.ixx`), `cg.db.tables.analysis` (`db.tables.analysis.ixx`) | — | `sqlpp23/core/name/create_name_tag.h` (macro-only) | sqlpp23 table models (namespace `cg::db::tab`), hand-written shape, tables do not reference each other: `core` holds metadata and strings, the kind/edge-type dictionaries, a read-only model of the sqlite catalog table, file registry, fingerprints, failure entries and realtime coordination, plus every alias tag used for aggregates and joins; `graph` holds the symbols/edges/includes/imports tables; `sites` holds type hints and call sites; `analysis` holds propagation slots, passthrough wrappers, external parameter args and external invokes, callback parameter evidence, callback handoff facts, contribution entries, and symbol contributions. Units that name a table model `import cg.db.tables;` themselves |
| `cg.clang` | `src/clang/clang.ixx` + `cg.clang.loader`, `cg.clang.capi` (`clang.capi.ixx`), `cg.clang.driver`, `cg.clang.tu` (`clang.tu.ixx`), `cg.clang.compile_db` (`clang.compile_db.ixx`), `cg.clang.bmi` (`clang.bmi.ixx`, an aggregation shell that only re-exports: six purely moved units — data model, manifest and artifact checks, toolchain and standard-library source discovery, switch handling, dependency scanning, interface-BMI build — `cg.clang.bmi.model`, `.manifest`, `.toolchain`, `.switches`, `.scan`, `.build`, plus the self-build pipeline `self_build_modules` split by stage into five class units `.route`, `.plan`, `.cache`, `.graph`, `.compose` (routing, scanning, cache, dependency graph, composition; the orchestration itself, the guards and the summary live in the compose unit); files `src/clang/clang.bmi.<suffix>.ixx`) | `cg.util` | `clang-c/Index.h` (in `cg.clang.capi` only) | `cg.clang.capi` re-exports CX types + RAII (`Str`, `Index`, `Tu`) + thin cursor facade (kind/spelling/location/children/…); `cg.clang.tu` parse + diagnostics; `cg.clang.compile_db` reads compile_commands.json, tokenizes command strings, builds per-TU argv |
| `cg.extract` | `src/extract/extract.ixx` + `cg.extract.model` (`extract.model.ixx`), `cg.extract.visitor` (`extract.visitor.ixx`, the family's top-level unit: holds the entry `extract` and the walker `Walker`'s walk-orchestration layer, and re-exports the common-helpers unit `cg.extract.visitor.common` (options, free functions, `Ctx`), the chain head `cg.extract.visitor.base` (`WalkerBase`: data members, nested types and the small functions shared by several layers) and the emit layer `cg.extract.visitor.emit` (`WalkerEmit`: emits records and edges per cursor kind without descending). `Walker` is the top of a public inheritance chain, one unit per layer, each inheriting the one below; files `src/extract/extract.visitor.<suffix>.ixx`) | `cg.clang`, `cg.util` | — | `cg.extract.model` plain record types (`SymbolRec`, `EdgeRec`, `IncludeRec`, `ImportRec`, `TuExtract`) + THE `unique_key` builder (single source of truth, §4); `cg.extract.visitor` walks one TU cursor tree and produces records (named-module imports from `CXCursor_ModuleImportDecl`, main-file filter). Pure: no DB, no I/O |
| `cg.analysis` | `src/analysis/analysis.ixx` + `cg.analysis.model` (`analysis.model.ixx`), `cg.analysis.collect` (`analysis.collect.ixx`, the family's top-level unit: holds the entry `collect` and the walker `Walker`'s walk-orchestration layer, and re-exports the common-helpers unit `cg.analysis.collect.common` and the walker's inheritance chain — the chain head `cg.analysis.collect.base` (`WalkerBase`: data members, nested types and the small functions shared by several layers) with the ten layers above it, `.cursor`, `.shape`, `.resolve`, `.types`, `.decls`, `.receiver`, `.hint`, `.evidence`, `.flow` and `.callsite`; `Walker` is the top of a public inheritance chain, one unit per layer, each inheriting the one below; the per-unit inventory is in "Unit layout of the large families" below), `cg.analysis.points_to` (`analysis.points_to.ixx`), `cg.analysis.propagate` (`analysis.propagate.ixx`, a shell: the top-layer `RunCtx` and the entry `run` stay here; it re-exports the four leaf units `cg.analysis.propagate.model`, `.symbits`, `.slots` and `.symbollookup` and the context inheritance chain — the chain head `cg.analysis.propagate.base` (`RunCtxBase`: data members, nested types and the shared small functions) with the nine layers above it, `.family`, `.sites`, `.types`, `.load`, `.snapshot`, `.edges`, `.closure`, `.fixedpoint` and `.finalize`, one interface unit per layer, each inheriting the one below; the two long functions, closure and fixed point, are each split inside their own layer into an orchestration function plus a few segment functions), `cg.analysis.snapshot` (`analysis.snapshot.ixx`), `cg.analysis.typeorder` (`analysis.typeorder.ixx`), `cg.analysis.dispatch` (`analysis.dispatch.ixx`) | `cg.clang`, `cg.db`, `cg.util` | — | Dynamic-dispatch analysis (schema v11). `model`: pure data + confidence ladder + the byte-identical `unique_key` builders (analysis cannot import `cg.extract`); `collect`: a second directed AST walk producing `TuAnalysis` (L0 clues: declaration, `new T`, aggregates, `make_unique/shared`, casts, `&obj`, arguments; pure data, no cursors leave the worker); `points_to`: the `TypeOracle` seam (stub today, whole-program pointer/alias analysis replaces only this module); `propagate`: L1 intra-function alias/return flow + L2 global worklist fixed point over persisted hints/call sites (bounded, deterministic); `snapshot` (`analysis.snapshot.ixx`) and `typeorder` (`analysis.typeorder.ixx`): the compact full dump of the propagation slot state — 144-byte slot records that are the in-memory records verbatim (stable string-table ids for identity, one deduplicated type-set arena shared by initial and previous-round sets, flat static-type and source-file id arrays, one raw text segment for the few texts that have no id), read back by mapping the file, one seeded xxh3 whole-file check against the hash kept in `meta` (the seed is the program identity string: app version, format version, slot-row version, schema version and a layout digest), then bulk copies plus the few pointer fixups; a fingerprint record holds exactly three fields — file id, command-digest offset and length (16 bytes, no padding) — and on read only key presence is compared (file id plus command digest): added files, erased files and changed command digests are reported dirty by the key symmetric difference, content changes of existing files arrive through the caller's dirty-file set, and a modification-time-only touch reports nothing (format version 4); the previous round's result stays read-only inside each record, the current round's values live in separate members, and the new snapshot is composed at write time (the snapshot is an accelerator only: delete it and the result is unchanged); `typeorder`: the per-round type table and rank-based truncation; `dispatch`: override-family ∩ dynamic type set → `virtual_dispatch` edges + candidate set + honest fallback. **Dependency fence (design ruling): analysis → db/clang only; graph/cli → analysis; extract/db/clang must never import analysis** (enforced by `tests/portability_scan.cmake`) |
| `cg.graph` | `src/graph/graph.ixx` + `cg.graph.build` (`graph.build.ixx`, the family's top-level unit: the public types and free functions of the detail namespace live in seven units `cg.graph.build.model`, `.files`, `.digest`, `.diagnostics`, `.keepalive`, `.indirect` and `.dispatchcommit`, which it re-exports; the indexer `Indexer` is the top of a public inheritance chain — the chain head `IndexerBase` (`cg.graph.build.base`) holds the data members, nested types and the small functions shared by several layers, and the member functions of each stage live in the ten stage units `cg.graph.build.plan`, `.pool`, `.closure`, `.survivors`, `.summary`, `.commitlease`, `.commitsymbols`, `.commitanalysis`, `.commitedges` and `.commitdispatch`, one unit per layer, each inheriting the one below. The class names on the chain are not visible to importers; this unit keeps only the top-layer `Indexer` and the convergence function; files `src/graph/graph.build.<suffix>.ixx`), `cg.graph.traverse` (`graph.traverse.ixx`) | `cg.extract`, `cg.analysis`, `cg.db`, `cg.util` | — | `cg.graph.build` batch import (two-phase: symbols first, then edge resolution cascade), true-incremental indexing (fingerprint stale check, include-closure dirty expansion, coverage-complete per-file replacement, module-BMI feed validation with named failure classes — SCHEMA.md §7); `cg.graph.traverse` BFS/shortest-path algorithms for callers/callees/impact/trace, change-set propagation (changes), include-cycle check (SCC over the resolved include graph; the IncludeResolver lives here and `cg.graph.build` imports the module so both sides share one resolution rule set) |
| `cg.cli.hook` | `src/cli/cli.hook.ixx` (aggregation shell: declares nothing itself and only re-exports the 18 submodules below, names stay in `cg::cli::detail`; files `src/cli/cli.hook.<suffix>.ixx`) + `cg.cli.hook.settings`, `.text`, `.childproc`, `.inject`, `.edit`, `.brief`, `.symbol`, `.digest`, `.locate`, `.impact`, `.changes`, `.inject.facts`, `.refs`, `.posttool.fast`, `.sessionstart`, `.pretooluse`, `.posttooluse`, `.commands` | `cg.util`, `cg.util.cstd`, `cg.util.regex`, `cg.db` (the `schema`, `store`, `query` and `hookjournal` submodules), `cg.graph.traverse`, `cg.cli.layout`, `cg.cli.parse`, `cg.cli.render` (`disclose`, `base`); plus the modules not re-exported by the umbrella `cg.cli`: `cg.cli.scan.names`, `cg.cli.lookup.name`, `cg.cli.render.disclose` and `cg.cli.hook.lookup` (their importers are the four rows above) | — | the `ccg hook` family: the three management actions install, uninstall and status (editing the hooks section of settings.json with an interval-preserving JSONC rewriter), the four handler actions pre-tool, post-tool, session-start and user-prompt-submit (read one hook-event JSON from standard input, answer on standard output in the documented shape, stay silent otherwise and always exit 0), and the worker action spawned by the launcher. The submodules fall roughly into three layers: the bottom holds independent tools (`settings` settings-file parsing and interval-preserving editing, `text` text primitives, `childproc` child-process spawning and budgets, `inject` injected-text rendering), the middle the query and analysis pieces (`edit` edit targets, `brief` query-intent brief, `symbol` query session, `digest` digest backlog, `locate` symbol location, `impact` impact set, `changes` change set, `inject.facts` injection facts, `refs` reference lines), the top the handlers and the entry (`posttool.fast`, `sessionstart`, `pretooluse`, `posttooluse`, `commands`); the launcher-plus-worker protocol of the regex lookup is in `cg.cli.hook.lookup` |
| `cg.cli` | `src/cli/cli.ixx` (umbrella: run_main, re-exports the whole family) + `cg.cli.parse` (`cli.parse.ixx`), `cg.cli.render` (`cli.render.ixx`), `cg.cli.runners` (`cli.runners.ixx`, shared spine: engine prep, command-list resolution, index tail, store-open and module-unit scan plumbing), `cg.cli.commands` (`cli.commands.ixx`: query runners + dispatch, which imports the four runner modules - the fan-in point), and the runner modules `cg.cli.index`/`cg.cli.update`/`cg.cli.msbuild`/`cg.cli.config` (`index`, `update` and `config` each own their entry function and private helpers inline; `cg.cli.msbuild` is an aggregation shell that re-exports three submodules — `cg.cli.msbuild.setup` (preparation: input and list, configuration list, workspace paths and toolchain discovery), `cg.cli.msbuild.channel` (the two channels: evaluate and build products, sandbox leak scan) and `cg.cli.msbuild.run` (running: the entry `run_msbuild`, translation to disk, per-configuration orchestration and registry write-back) — files `src/cli/cli.msbuild.<suffix>.ixx`; the entry is no longer inline and the whole flow is split into six classes that hold their data by value, each stage being a member function of those classes) | `cg.graph`, `cg.db`, `cg.util`, (`cg.clang`, `cg.msbuild` in the runner/spine modules only) | — | `cg.cli.parse` argv → `Command` variant + usage/exit-2 errors; `cg.cli.render` text and JSON output shapes (JSON via `cg.util.json`); `cg.cli.runners` the shared spine; `cg.cli.commands` query runners + dispatch; the runner modules own their entries: `index`, `update` and `config` inline, while `msbuild` and `hook` are aggregation shells that re-export their submodules (former implementation units - all interfaces since the dotted-name module refactor retired the BMI-less split). Layering is acyclic: commands → runner modules → runners → parse/render; the umbrella re-exports everything so `import cg.cli;` is unchanged |
| `app.main` | `src/app/main.ixx` | `cg.cli` | — | `export int main()` (proven pattern; clang's `-Wmain-attached-to-named-module` is benign noise). Top-level try/catch, exit-code mapping |
| `cg.test.harness` | `tests/test_harness.ixx` | `cg.util` | — | tiny assert/count harness (`CG_CHECK`, `cg::test::run(name, fn)` registry); no external test framework is in the allowed third-party set |

Split rule: when any single `.ixx` would exceed ~300 lines, split it into a new
dotted-name submodule (`cg.util` -> `cg.util.json`); the umbrella interface
file re-exports submodules with `export import cg.util.json;` and declares
nothing bulky itself. (Historically these were module partitions; the
dotted-name module refactor dissolved the partition syntax into plain
dotted-name modules, so the umbrella `import cg.util;` surface is unchanged.)

### Unit layout of the large families

The original file name of a family stays as the shell (or the family's top-level
unit) and the module name is unchanged; the shell re-exports only the units that
carry the public interface, internal names stay invisible (detail namespaces
that were already inside an export block are still re-exported wholesale).
The units under a shell fall into two kinds:

- Purely moved units: the free functions, types and constants of the original
  file that could be cut apart by responsibility, each moved into its own unit
  with its body untouched (for example the seven detail units of graph build,
  the six purely moved units of module interfaces, the six submodules of the
  platform family, the eighteen submodules of the hook family, and the
  statement table and the implementation structure of the store family).
- Layered-inheritance units: a file dominated by one large class (the `Indexer`
  of graph build, the two `Walker`s of collect and extract, the `RunCtx` of
  propagate, the `GraphStore` of the store) becomes a public inheritance chain
  — data members, nested types and the small functions shared by several
  layers sit in the chain head, every other layer is one interface unit
  inheriting the layer below, member functions stay member functions, and calls
  may only go from a layer to the layers below; all inheritance is public, no
  virtual function is added, and only the original class name is visible from
  outside. When the chain head's constructor takes parameters, every layer
  forwards it with `using`; for same-named overloads across layers the upper
  layer must add a `using` for the lower layer's function; a change to the chain
  head recompiles the whole chain. A layer unit imports only the layer below
  plus the modules it really uses, never the whole chain. A member function
  with a large body is written as in-class declaration plus out-of-class
  definition in the same unit, so the body stays out of the interface artifact.

The collector family (`cg.analysis.collect`) is laid out as follows (arrows go
from the imported unit to the unit that imports it, the inheritance chain from
bottom to top; the member functions of each layer are listed in the module
comment of its unit):

```mermaid
flowchart BT
    C["cg.analysis.collect.common<br/>options, free functions, constant tables, record structs"] --> B
    B["cg.analysis.collect.base<br/>WalkerBase: data members, nested types, shared small functions"] --> CU
    CU["cg.analysis.collect.cursor<br/>WalkerCursor: cursors and keys"] --> S
    S["cg.analysis.collect.shape<br/>WalkerShape: structural tests"] --> R
    R["cg.analysis.collect.resolve<br/>WalkerResolve: resolution"] --> T
    T["cg.analysis.collect.types<br/>WalkerTypes: type hints"] --> D
    D["cg.analysis.collect.decls<br/>WalkerDecls: declaration-time collection"] --> RC
    RC["cg.analysis.collect.receiver<br/>WalkerReceiver: receivers"] --> H
    H["cg.analysis.collect.hint<br/>WalkerHint: expression hint inference"] --> EV
    EV["cg.analysis.collect.evidence<br/>WalkerEvidence: callback parameter evidence"] --> FL
    FL["cg.analysis.collect.flow<br/>WalkerFlow: assignments and local variables"] --> CS
    CS["cg.analysis.collect.callsite<br/>WalkerCallsite: call sites"] --> W
    W["cg.analysis.collect (top-level unit and shell)<br/>Walker: function, visit, run, walk_project_template_instances, collect_instance_virtual_call; entry collect"]
```

| Unit | Class | Holds |
|---|---|---|
| `cg.analysis.collect.common` (`analysis.collect.common.ixx`) | — | `CollectOptions`, the aliases of the detail namespace, free functions and constant tables, record structs and the enum `AddressofChain` |
| `cg.analysis.collect.base` | `WalkerBase` (chain head) | data members, nested types (`FieldTarget`, `SlotRef`, `ReceiverInfo`, `OutValueEvidence`), the constructor, the small functions shared by several layers |
| `cg.analysis.collect.cursor` | `WalkerCursor` | cursors and keys: basic expression reading, keys, leaf functions of callee resolution |
| `cg.analysis.collect.shape` | `WalkerShape` | structural tests: pointer shells, passthrough getters, member chains, operator and receiver shapes |
| `cg.analysis.collect.resolve` | `WalkerResolve` | resolution: cached tests, slot and function-target keys, iid-locked results, address-of evidence |
| `cg.analysis.collect.types` | `WalkerTypes` | type hints: expression type keys, slot references, out-parameter wrapper tests, shell argument positions, out-of-bounds fields |
| `cg.analysis.collect.decls` | `WalkerDecls` | declaration-time collection: fields and parameters, container element slots, initialization and store consumption, out-parameter shell binding, external instance bodies |
| `cg.analysis.collect.receiver` | `WalkerReceiver` | receiver descriptions, factory storage and operator bridges, out-parameter write-back evidence, indirect calls, container copies |
| `cg.analysis.collect.hint` | `WalkerHint` | expression hint inference (`hint_from_expr` and `hint_from_call`, split out of its call-expression branch), iid-locked call shapes, consumption of shell stores and out-parameter write-back |
| `cg.analysis.collect.evidence` | `WalkerEvidence` | callback parameter evidence: recognition of sites where a parameter is stored or forwarded, the instance evidence scope, evidence row emission and the evidence row key |
| `cg.analysis.collect.flow` | `WalkerFlow` | assignments and local variables: assignment statements, local and global variable declarations, container write sets, cast claims and container element flow clues |
| `cg.analysis.collect.callsite` | `WalkerCallsite` | call-site collection: call expression classification, constructor calls, and tool write-back call sites |
| `cg.analysis.collect` (`analysis.collect.ixx`) | `Walker` (top layer) | the entry `collect`; the walk orchestration `function`, `visit`, `run`, `walk_project_template_instances`, `collect_instance_virtual_call` |

### Hash tables with string keys

Hash tables whose keys are `std::string` or `std::string_view` are not written as raw `std::unordered_map` / `std::unordered_set`; they always use the container aliases in `cg.util`: `cg::util::StringMap<V>`, `cg::util::StringSet`, `cg::util::StringViewMap<V>`, `cg::util::StringViewSet`. The aliases hash with `cg::util::string_hash` and compare with the transparent `std::equal_to<>`, so a lookup can pass a `string_view` directly without building a `std::string` first; switching the hash algorithm means changing `string_hash` in one place. `string_hash` takes its hash values from xxh3 (through the facade `cg.util.xxhash`, seed zero). The GCC standard library stores the hash code inside a node only for hashers registered as slow or whose call operator may throw, and recomputes it on insertion, on every node walked in a bucket, on rehash and on erase otherwise. Registering means specializing an internal trait of the standard library, and a unit that only does `import std;` can see neither that name nor macros from the standard library headers such as `__GLIBCXX__`, so `string_hash` is not registered: under the GCC compiler (`__GNUC__` and not `__clang__`, see `cg::util::is_gcc`) the call operators of the project's own hashers (`string_hash` for string keys; `SlotIdHash`, `SlotKeyHash` and `EdgeFeed::KeyHash` for integer keys) are declared `noexcept(!cg::util::is_gcc)` (they never actually throw), which makes the standard library store the hash code; the other two compilers keep `noexcept`. All of the project's own hashers follow this one rule. Do not use the heterogeneous `erase` (passing a `string_view`): the libc++ bundled with the clang build tree does not have it yet. Hash tables with keys of other types keep using the standard containers.

### Where lookup hashes come from

Lookup hashes are built three ways. String keys, type-set segments (a run of contiguous integers) and the string fields of composite keys use xxh3 through the facade `cg.util.xxhash` calling the xxHash release, seed always zero. A composite key made only of integers folds the integers as is, without the standard hash: the site key of five integers in the commit stage goes through `mix_hash` from `cg.util` one integer at a time; a slot key of two ids is not served by a single mixing step (small integers only reach the low bits), so it uses `pair_hash` from `cg.util` (the two numbers are packed into 64 bits, then one multiplication spreads them). Both are faster than xxh3 on a dozen bytes, while some standard libraries multiply byte by byte on integers. A composite key with strings (edge identity, the deduplication keys of hints and call sites) hashes each string field once with xxh3 and folds the integers and small flags as is with `mix_hash`. The library's streaming interface is not used. Hash tables whose key is a single integer keep the standard hash. The "did it change" decisions for file contents, commands and manifests use the content digest SHA-256; that is not a lookup hash and is out of scope here.

The hash function determines the traversal order of a hash table. Wherever a result depends on traversal order — the traversal output goes into printed output, into the database, or there is first-come-first-served logic — sort explicitly instead of relying on it: changing the hash algorithm or the compiler's standard library changes the traversal order.

### C-interface resources: ownership rule and wrapper units

Resources handed out by C libraries and OS interfaces — dynamic-library
handles, file and process handles, shared-memory handles and views,
prepared statements, strings and arrays owned by the engine, interface
pointers, runtime contexts — are always managed by the object that owns
them. Such an object is called an owning object here: it may be an owning
pointer with a deleter (`OwnedPtr` of `cg.util.handle`) or a dedicated
class; its destructor hands the resource back. Six rules:

1. **Take over on acquisition.** Calls that take a resource straight from a
   C interface appear only in the wrapper unit for that kind of resource,
   and the resource is handed to an owning object at once; no raw pointer
   waits for a manually paired release.
2. **Release calls live only in the owner's lifetime functions.** That is
   the owner's destructor, move assignment, release function, the rollback
   of a failed constructor, and the bodies of deleters or bridge release
   functions called only from those places. Even inside wrapper units no
   ordinary function pairs a take and a release by hand.
3. **Business code does neither.** Units outside the wrapper units write no
   release calls and take no resources straight from C interfaces; they
   only use the wrapper classes and facade functions.
4. **Process-level resources that are never released by design are handed
   over explicitly and registered in one place.** After a successful load
   or creation the owning object's `release`-style member hands ownership
   to the process-level state explicitly, which records it together with
   the reason it stays; releasing it at process exit is not required. Paths
   that fail on the way are still released by the owning object's
   destructor.
5. **Tests may call a C interface directly in two situations only**: the
   subject under test is the primitive itself (a protocol test), or the
   subject is the wrapper class compared against the raw library. Such test
   files are registered one by one with their reason; even they do not
   hand-write releases — resources are held by owning objects inside the
   test.
6. **Exception.** Crash protection runs no destructors while recovering
   from a hardware fault (see `cg.util.guard`); the rule does not apply to
   resources inside a guarded point. The existing convention — only leaf
   work that can be discarded as a whole runs under the guard — is kept as
   is.

```mermaid
flowchart LR
    B["business units<br/>cli, graph, analysis, msbuild, ..."] -->|"wrapper classes and facade functions only"| W["wrapper units<br/>see the list below"]
    W -->|"take resources"| C["C libraries and OS interfaces"]
    W -->|"handed over at once"| O["owning object<br/>destructor, move assignment, release function, deleter"]
    O -->|"release calls only in these places"| C
    O -.->|"resident by design:<br/>ownership handed over explicitly"| P["process-level state<br/>registered with the reason"]
```

Wrapper units: each kind of interface appears directly only in the units
below; every unit outside the list is business code.

| Resource family | Wrapper units | Notes |
|---|---|---|
| OS handles, system buffers, dynamic-library handles, mapped views, interface pointers | `cg.util.handle` (`src/util/util.handle.ixx`), the `cg.util.platform` family (the six submodules that call system interfaces and take or release resources directly: `cg.util.platform.process` (process probes), `.environment` (environment and text conversion), `.cpu` (processor detection), `.file` (file system), `.exec` (portable child-process capture), `.childrun` (the Windows-only configured capture), files `src/util/util.platform.<suffix>.ixx`; the aggregation shell is `src/util/util.platform.ixx` and declares nothing itself) | `cg.util.handle` provides the generic owning handle `Owned` and a set of deleters, and `cg.util.ownedptr` provides `OwnedPtr`, the owning pointer with a deleter that takes a pointer handed back by a C interface through an out parameter straight into the owner; neither allocates on the heap, so both may sit on the hook and child-process spawn paths; the functions of `cg.util.platform` take over a handle the moment they get one. System calls on the crash path belong to `cg.util.crashdump` (`src/util/util.crashdump.ixx`), C runtime differences to `cg.util.cstd` (`src/util/util.cstd.ixx`) |
| Loading the LLVM engine library | `cg.clang.loader` (`src/clang/clang.loader.ixx`), `cg.clang.capi.api` (`src/clang/clang.capi.api.ixx`) | `Library` owns the dynamic-library handle and unloads it in its destructor; after a successful load it hands over ownership, and the engine library stays resident until process exit by design (§9) |
| Strings, translation units, indexes, diagnostics, token arrays and overridden-cursor arrays handed out by libclang | `cg.clang.capi.api`, `cg.clang.capi.model`, `cg.clang.capi.cursor`, `cg.clang.capi.type` (`src/clang/clang.capi*.ixx`) | `Str`, `Tu`, `Index`, plus three owners in the `detail` namespaces of the model and cursor facade units (single diagnostics, token arrays, overridden-cursor arrays); taking and handing back happen only inside the facade |
| Raw SQLite interface | the six units of the `cg.db.store` family that call the sqlite interface directly or use its macros — `cg.db.store.statements` (statement indices and statement construction), `cg.db.store.core` (the implementation structure `Impl` and the parameter-binding helpers), `cg.db.store.base` (the chain head `GraphStoreBase`: data members, the transaction guard `Tx`, connection bootstrap, string interning), `cg.db.store.symbols`, `cg.db.store.sidecaches` (bypass caches) and `cg.db.store.lease` (leases and coordination events), files `src/db/db.store.<suffix>.ixx`, each including `<sqlite3.h>` in its own global module fragment; the facade `cg.db.store` (`src/db/db.store.ixx`) and the other six layer units (`.files`, `.typehints`, `.unresolved`, `.payload`, `.callback`, `.contrib`) neither include it nor call it directly —, `cg.db.native` (`src/db/db.native.ixx`), `cg.db.hookjournal.connection` (`src/db/db.hookjournal.connection.ixx`) and `cg.db.hookjournal` (`src/db/db.hookjournal.ixx`) on top of it | The lazily prepared native statements of the three bypass tables (the coordination audit table and the two head-cache tables) are held by owning pointers; `NativeStatement`, `NativeText` and `exec_native` serve units that need hand-written statements. The connection and prepared-statement classes of the typed query library sqlpp23 are the owners themselves. In the hook journal's connection layer the connection is a member of the sqlpp23 connection class and the statement slots (`NativeStatement`) are declared after it and destroyed before it; every statement whose result code matters (transaction begin and end, the version, every query and update) takes its result code from the outcome of stepping, text parameters go through `bind_text`, and only the whole schema text goes through `exec_native` |
| JSON (yyjson) | `cg.util.json` (`src/util/util.json.ixx`) and its bridge `src/util/util.json.bridge.cpp` | The facade's destructors and deleters each release exactly once through the paired bridge release function |
| Syntax parsing (tree-sitter) | `cg.util.treesit` (`src/util/util.treesit.ixx`) | `Tree`, `Parser` |
| Regular expressions (PCRE2) | `cg.util.regex` (`src/util/util.regex.ixx`); `cg.util.pcre2` is a pure re-export | `Pattern` owns the compiled pattern, the match data block and the match context |
| The C# object host (hostfxr, COM, the object protocol) | the four Windows units of the `cg.util.cshost` family: `cg.util.cshost.engine` (engine state, host-interface self-declarations, owning aliases), `cg.util.cshost.hostfxr` (candidate-plan discovery), `cg.util.cshost.chain` (loading and chain selection), `cg.util.cshost.channel` (channels and command payloads), files `src/util/util.cshost.<suffix>.ixx`; none of them is re-exported by the aggregation shell `src/util/util.cshost.ixx`, and units outside the family must not import them | `CsRef` holds the shim-side object by reference count; the dynamic library, the runtime context, interface pointers, shared-memory handles and views, and result strings are taken over on acquisition; the three object-protocol primitives are exported for protocol tests only (the `protocol_test` namespace). `cg.util.cshost.protocol` reaches the host only through the reference-counted handle and the three protocol primitives, so by the list's criteria it is outside the list; `cg.util.cshost.model` holds protocol types only |

Test files registered as calling interfaces directly (the registered
exceptions of rule 5):

- `tests/shellscan.test.ixx`: the object-protocol test; its subject is the
  primitive itself, so it calls the three primitives through the protocol
  test face; file handles are held by `Owned`, and the shim-side objects it
  creates are held by an owning object inside the test, the destroy results
  still being checked by assertions.
- `tests/regex.test.ixx`: compares against the engine's raw return codes;
  the three engine resources are held by an owning object inside the test.
- `tests/cli.test.ixx`: the descriptor owner carried by the file-descriptor
  redirect fixture; the close call appears in its reset function only. A C
  runtime file descriptor is not a kernel handle, so the generic owning
  handle cannot manage it.
- `tests/handle.test.ixx`: the subject is the wrapper class compared with the
  raw interface; the resource-count probes have to make their own handles,
  and every release goes through an owner.
- `tests/clang.test.ixx`: the dynamic-library owner compared with the raw
  interface; the engine-switch case has to take the copy engine's handle by
  module name, and the handle is handed to `Library`, which unloads it.
- `tests/sqlite_smoke.c`: a plain-C smoke test, treated as test data.
- `tests/crashdump.probe.ixx`: the probe of the crash-dump matrix, treated
  as test data. In its multi-thread crash form the two worker-thread
  handles get no owner: the process crashes right away, and the handles
  are reclaimed when it terminates.

A few more units include the platform headers than the two lists above:
some units make system calls that involve no resource (reading the current
directory, reading environment variables, probing file attributes, getting
the module file name) and include the headers for that; taking and
releasing resources happens only in the wrapper units.

### CMake target structure

- `cmake/CcgUtils.cmake` — helpers (module file-set adder, module-target
  finalizer, DLL copy, test registration; code in §8.5).
- Object library `cg_core` — owns ONE `PUBLIC FILE_SET CXX_MODULES` file set
  containing every `src/**/*.ixx`, `SYSTEM` off, links the third-party set.
  Object libraries with PUBLIC CXX_MODULES consumed by executables are a
  proven shape on this machine (sqlpp23's own `sqlpp23::sqlite3_module` is
  exactly this). If that ever misbehaves, the documented fallback is
  per-executable file sets listing the needed `.ixx` files directly (a shape
  likewise validated end-to-end).
- Executables `ccg`, `cg_test_util`, `cg_test_db`, `cg_test_clang`,
  `cg_test_extract`, `cg_test_graph`, `cg_test_cli` — each links `cg_core`
  and (for tests) `test_harness.ixx` from the tests file set.

## 2. Data flow

```
compile_commands.json
        |  cg.clang.compile_db  (JSON via cg.util.json; tokenize "command",
        |                       keep argv[1:], drop "-c" and "-o <path>")
        v
 per-TU: cg.clang.tu parse(argv, CXTranslationUnit_DetailedPreprocessingRecord)
        |                       (+ diagnostics, severity >= error collected)
        v
 cg.extract.visitor        one TuExtract = {symbols, edges, includes, errors}
        |                       (records carry structured callee metadata,
        |                        unique_key built by the ONE shared function)
        v
 cg.graph.build            freshness: stat (mtime+size) fast path, sha256
        |                       confirm on stat change, per-entry command
        |                       digest (SCHEMA.md §7); dirty-set expansion
        |                       through the includes graph; parallel
        |                       parse+extract of dirty TUs (worker pool)
        |                  phase A: upsert ALL symbols of the whole batch
        |                       (stable sym_id via ON CONFLICT unique_key),
        |                       build in-memory name index
        |                  phase B: resolve + upsert edges (2-tier cascade, §5),
        |                       upsert includes, per-file purge for re-index
        |                       (coverage-complete files only)
        v
 SQLite (cg.db)  --- cg.graph.traverse <--- cg.cli.commands <--- render
```
Extraction is a pure function `(argv) -> TuExtract`; only `cg.graph.build`
talks to the DB. That seam is what keeps a future multi-threaded index
(§7) and unit tests cheap.

The `cg.extract.visitor` and `cg.graph.build` in the diagram are each the
top-level unit of a family (module names unchanged, so importing them is
written exactly as before): the extract-walker family is four units — the
common-helpers unit, the chain head `WalkerBase`, the emit layer `WalkerEmit`
and the top-layer `Walker`, three public-inheritance layers, with the entry
`extract` in the top-level unit; the graph-build family is nineteen units —
the seven purely moved units of the detail namespace, re-exported by the
top-level unit, and the indexer `Indexer` as the top of an eleven-unit public
inheritance chain (the chain head `IndexerBase` plus ten stage units), with
`Indexer`'s entry `run` and the convergence function `converge_dispatch` in
the top-level unit.

## 3. Error handling

- Errors are exceptions internally (`std::runtime_error` subtypes; no custom
  exception hierarchy in v1 — boring beats clever). Module interfaces are
  exception-neutral; nothing catches-and-swallows across layers.
- `app.main` catches `std::exception` last: prints `ccg: error: <what>` to
  stderr, exit 1. Usage errors (unknown command/flag, missing operand) are
  raised by `cg.cli.parse` as `UsageError`, printed with the usage text,
  exit 2.
- Recoverable per-TU failures never abort an index run: a TU that fails to
  parse is recorded `parse_status = failed` with `error_count` and
  `last_error` in `files`, its (possibly partial) extraction is discarded,
  and the run continues; the summary reports failed TUs; the run still exits
  0 (the DB is usable). This mirrors the reference projects' behavior.
- CLI honesty contract: a payload with
  a non-empty `error` or `partial:true` exits 1; `truncated:true` alone exits
  0 (counts/risk are still computed over the full set); listing caps never
  cap the reported counts.

## 4. Symbol identity and resolution (extract + graph.build)

- `unique_key` (format measured on reference corpora, byte-identical on both
  node and edge side because ONE function in `cg.extract.model` builds it):
  `kind|namespace|name|defining_file_path[|p<sig_hash>][|c]`
  (`|c` marks const methods; the param suffix only for function-like kinds).
  It is interned in the `str` table; `symbols.unique_key_id` is UNIQUE, so
  sym_id is stable across re-indexes — per-file replacement depends on it.
  `sig_hash` is the xxh3 value (64-bit, seed zero, through `cg.util.xxhash`)
  of the parameter type skeletons (joined by commas), reinterpreted as a
  signed 64-bit integer; `cg::util::sig_hash_of` is its only implementation in
  the tree. Changing the hash algorithm changes the unique keys of overloaded
  symbols, so existing databases have to be rebuilt.
- Signature identity is computed from type skeletons
  (`cg::clang::arg_type_skeletons`): a skeleton encodes the canonical
  structure of a type recursively — pointers, references, arrays and function
  types take their inner type, records and enums take the declaration's USR,
  builtin types take their kind id (C `_Bool` and C++ `bool` share one id),
  qualifiers are recorded separately; the top-level `const`/`volatile` of a
  function parameter is stripped before encoding (a declaration spelling
  `std::string_view` and a definition spelling `const std::string_view` are
  one function). Dependent types (template parameters and the like) have no
  structure to walk, so they fall back to the text the engine prints,
  normalized as a lexical token sequence (whitespace is not a token, so
  `decltype(&C::X)` and `decltype(& C::X)` are one type; whitespace inside a
  string literal is kept verbatim). One declaration therefore lands on one
  unique key across C and C++ translation units, across namespace or type-
  alias spellings, and across top-level qualifier differences between a
  declaration and its definition. Cases that still take two rows:
  `wchar_t`, `char16_t` and `char32_t` (different kind ids in C and C++) and
  a parameter of prototype-less function-pointer type (the two languages
  disagree on its meaning).
- Display spelling (`symbols.param_types`) is for display only and plays no
  part in resolution: the spelling comes from a C++ translation unit (symbol
  flag `from_cxx`); once any C++ translation unit has observed a
  declaration, an incremental batch with C emitters only does not overwrite
  the stored spelling or the flag. Known boundary: after every C++ observer
  is removed from the compile database, with both the header and the C files
  untouched, the database keeps the old C++ spelling until the next full
  index or a header change.
- Two-phase import (§2) exists because TU A's call target lives in TU B;
  resolving against a complete symbol index removes TU ordering sensitivity.
- CALLS resolution rules:
  - Static call edges (`calls`) require exact resolution only and never guess
    by bare or partial name; their `confidence` is always `1.0`. Ordinary calls
    require an exact match on name, parent record, namespace, signature hash,
    and `const`-qualification; dependent calls inside template bodies link
    using exact evidence collected from instantiated template bodies (`1.0`).
  - Call sites whose target cannot be resolved are not linked to any symbol
    and do not vote in contribution accounting. Instead, their source callee
    expression text and reason (`dependent_uninstantiated`, `generic_lambda`,
    `target_not_indexed`, or `macro_or_unrecognized`) are recorded in the
    `unresolved_calls` side table and reported separately in the index summary
    (`unresolved calls recorded: N`), keeping `unresolved edges dropped`
    distinct. On the query side, `callees` and `context` render these in a
    dedicated section after resolved calls (`unresolvedCalls` in JSON, with
    exit code 0 when only unresolved calls exist); `callers` and hook
    injection omit this section.
  - Among the other deferred edges, the `uses` and `type_alias` targets
    take their identity from the declaration: when the target's definition
    is visible the edge carries the exact key and links directly (`1.0`);
    only a project-internal forward declaration defers by name — name,
    namespace and parent all taken from the declaration. When no
    declaration is reached (built-in types, function types, template
    parameters) or the declaration lies outside the project roots, neither
    edge kind is emitted; the `type_alias` edge additionally counts one
    drop for a target outside the project at the extraction stage (`uses`
    edges are not counted). These extraction-stage drops are summed into
    the index summary line `edges dropped, target outside project: N`
    (the same line also counts out-of-root callees and base classes; it
    covers only the translation units parsed in this run and stays
    apart from `unresolved edges dropped`). When a type alias targets an
    alias or enum that was instantiated from a class template's member (a
    member alias or member enum of a class template instance), the walker
    registers only the member written in the template, so the library has
    no node for that target: no edge is emitted either, but the target
    lies inside the project and nothing is counted as dropped.
  - The name-deferred edges (overrides, type aliases, uses) resolve in a
    2-tier cascade (`1.0` exact / `0.7` namespace-tail match); when
    neither tier matches the edge is unresolved and counted as dropped,
    and a library symbol that merely happens to be the only one with that
    bare name is not taken. A candidate must have the kind the target
    metadata took from the declaration (record or enum for a `type_alias`
    edge, always record for `uses`). When a candidate is defined in a
    file outside the emitting translation unit, it is skipped if another
    file holds another definition with the same identity, and that check
    also looks only at candidates of that kind. In the C idiom of a
    same-name opaque handle (`typedef struct lua_State lua_State;`) the
    alias and the record share name, namespace and parent and differ only
    in kind: the alias is neither its own target nor another definition
    of the record in a different file. `virtual_dispatch` edges continue
    to use `1.0` / `0.7` / `0.4` / `0.0`.
- Call-edge hygiene (measured on the reference projects): skip `operator`
  overload calls, non-call syntax expressions (such as dependent member field
  accesses), explicit cast keywords, compiler-internal prefixes (`_M_`, `__`,
  `_X`), and stdlib container methods; gate resolved callees by project-path
  allowlist (symbols whose defining file is under an indexed root).
- Caller resolution: enclosing function via `semantic_parent` chain first,
  smallest-enclosing line-range map second (MEMBER_REF_EXPR's chain can skip
  the method — measured on the reference projects). The line-range map is
  built per TU during the same walk.
- Definitions-only nodes (`is_definition()`), except pure-virtual methods
  (declaration-only by nature) — prevents .h decl + .cpp def double nodes.
  Cross-TU duplication (every TU re-parses shared headers) collapses in the
  per-batch in-memory dedup by unique_key, then again in the UPSERT.
- Namespace is NOT a node kind (a deliberate deviation from the reference
  projects):
  symbols carry `ns_id` (interned full namespace path). Namespace nodes would
 add a node class and membership edges for zero v1 query value; namespace-tail
  matching in tier 2 works on the interned string. Record membership is
  likewise NOT an edge: `symbols.parent_id` (an economy twist measured on
  the reference projects).
  Edges mean semantic relations (calls/extends/overrides/alias/friend), not
  scoping.

## 5. Edge semantics

| type | src → dst | notes |
|---|---|---|
| `calls` | caller fn → callee fn | CALL_EXPR.referenced PLUS MEMBER_REF_EXPR.referenced (filtered to function/method kinds; closes the iface/proxy gap). One row per distinct site (`UNIQUE(src,dst,type,site_file,site_line)`; evidence from reference corpora: collapsing sites lost 7/7 call sites in one function); `occurrences` counts re-observations of the same site across TUs |
| `extends` | derived record → base record | from CXXBaseSpecifier children; attrs bits: access (public/protected/private), is_virtual |
| `overrides` | method → base virtual method | via virtual-signature match along extends chains; destructor name mapping `~D`→`~B` |
| `type_alias` | typedef/alias → target type | the target takes its identity from the declaration through the same target resolution as `uses`: after the declaration named by the underlying type is unwrapped through pointers, references, arrays and elaborated keywords, a visible definition yields the exact key — a record, an enum or another alias (the walk stops at that alias, never piercing through to the record behind it), and a class template specialization folds onto the primary template; only a project-internal forward declaration defers by name, and the name resolution admits only candidates of the kind taken from the declaration (record or enum), so the alias of a same-name handle never links to itself; when no declaration is reached (built-in types, function types, template parameters) or it lies outside the project roots, no edge is emitted and the extraction stage counts one drop for a target outside the project; a member alias or member enum instantiated from a class template (a member of a class template instance — only the member written in the template is in the library) emits no edge and counts no drop; a repeated declaration whose target is the alias itself emits no edge and counts no drop either; these drops are summed into the index summary line `edges dropped, target outside project: N`, apart from `unresolved edges dropped` |
| `friend_of` | friend fn/class → granting record | |
| `specializes` | explicit/partial specialization → primary template | only if the §6 probe proves clean; otherwise not emitted in v1 |
| `uses` | declaring symbol → referenced record | declared-type references: the field's own type, a function's parameter/return types, and locals/namespace-scope variables in its body (the function owns those). Canonicalized: cv/ref/pointer/array stripped, typedefs resolved, specializations folded onto the primary template, template arguments walked (std::vector<Widget> → Widget). External records (std, system headers) create no edge; incomplete project types defer by name (the alias of a same-name handle such as `typedef struct lua_State lua_State;` does not count as another definition of the record in a different file, so the edge links to the definition as usual). attrs bits 0-2: site flavor (field/param/return/local/variable). Powers record-level impact (§5 note in CLI.md) |
| `virtual_dispatch` | caller → concrete override target | virtual-dispatch evidence derived by static type analysis; attrs carry dispatch and inferred bits; confidence 1.0 / 0.7 is positive evidence, 0.4 weak inference, 0.0 a family-level marker; queries consume positive evidence by default (see the dynamic-dispatch section in CLI.md) |
| `callback_reg` | callback supplier → callback target | callback registration and handoff clue re-emitted by the dispatch commit stage (cleared as a whole first), confidence 0.7; `attrs` bits 0-3 are source bits: platform system API list (the callee name is in the platform list and the callee is declared outside the project roots, `call_sites.callee_external` is 1; a same-name function written inside the project is not a platform API — its call site resolves to the in-library symbol as usual and goes through behavior induction, and no specific header name is consulted), parameter called in the function body, parameter stored, parameter forwarded, ORed across multiple sources; stored and forwarded facts come from `callback_param_evidence` and belong to a fact subject (function symbol, template instantiation USR), where the empty instantiation is the parent node shared by all instantiations; forwarding relations propagate backwards through the closure by target subject, and edge emission takes the fact subject nodes of the call site's actual instantiations from `template_inst_calls`; behavior-sourced edges are the line-granularity projection of the site-granularity, subject-granularity callback handoff fact table `callback_handoff_sites` folded by the edge's natural key with ORed source bits (edge identity stops at the line, facts finer than a line live in the site-granularity fact table, and no auto-increment edge id is referenced); a supplier is not a caller: never part of `callers`/`callees`/`impact`/`trace`/`changes`, displayed only as its own edge group in `context` (platform sources use `registered by`/`registers`, behavior sources use `handed off by`/`hands off`), and named by the zero-caller hint; query JSON can include contributing evidence entries (the edge's natural key reads the handoff facts, evidence joins by fact subject — callee function, parameter position, instantiation USR — and is filtered by the fact rows' source bits, main file and command digest via `contrib_entries`, with `instUsr`/`relatedInstUsr` when non-empty) to explain multiple paths |
| `indirect_calls` | caller → resolved call target | indirect call relation for function pointers, member pointers, and instance bridges; attrs resolution bits are `indirect_exact` (confidence 0.8, unique target) or `indirect_candidate` (confidence 0.7, one of a bounded multi-target set). Queries judge the tier by attribute bits: exact edges are first-class inferred call relations in multi-hop walks of the six commands by default (`[indirect call 0.80]` in text; JSON `dispatchSource: "indirect_calls"`, `indirectTier: "exact"`, `dispatchConfidence`); candidates are disclosed only under `--dispatch-fallback` with a downgrade mark propagated along the chain and never enter risk scores or direct counts; unresolved indirect calls stay only in `call_sites` (`indirect=1`, `fallback_reason=indirect_call`) and emit no edge |

Query consumption rules: indirect call edges and static `calls` edges are
different sources and never replace each other; existing deduplication and
merge rules apply to the same pair and site. Candidate indirect chains are
disclosed only as downgraded entries in fallback mode. Callback
registration edges never impersonate call relations. Tier judgment,
candidate filtering, and annotation vocabulary each have one implementation
shared by the query core and the renderers.

File relationships are NOT edges (files are not symbols): DEFINES is implied
by `symbols.file_id`; includes live in their own tiny `includes` table
(a shape measured on reference corpora) which also powers `check`-style cycle queries later.

## 6. Template instantiation strategy

Chosen: **option 1 — primary templates only** (a policy validated on an
earlier code-analysis project, which shipped exactly this and deleted its
instantiation extractor as dead code):

- The template's own cursor IS the node; `flags.is_template` plus
  `template_params` (JSON, from TEMPLATE_TYPE_PARAMETER children);
  partial specializations flagged `is_partial_spec`.
- Implicit specializations (`Foo<int>`) produce no cursors in a libclang
  walk — synthesizing nodes from TYPE_REF spellings (option 2) is proven
  fruitless by the reference project; a full instantiation graph (option 4)
  violates storage economy. Both rejected.
- Guarded probe (during M3): measure `clang_getSpecializedCursorTemplate` on
  the reference corpus; if it resolves cleanly for explicit instantiations and
  partial specializations, emit `specializes` edges with the argument count
  as an edge attr — still zero synthesized nodes. If noisy or slow: drop it
  and record the deviation. Rationale: zero-risk declaration fidelity now,
  one cheap C-API call for the only instantiation relation
  libclang can actually see.
- Instantiation-level dependent call evidence and query surface: no synthetic
  instantiation symbol nodes are created; after the primary AST walk finishes,
  a shared two-phase breadth-first walker collects all project template
  instantiation seeds across the translation unit (including function bodies,
  global and static variable initializers, default member initializers, and
  default parameter arguments) and then drains the FIFO queue level by level to
  walk instantiation bodies (default per-TU budget of 2,000 bodies), recording
  resolved dependent calls per instantiation in `template_call_evidence`, seen
  instantiations (and budget truncation flags) in `template_seen_instances`,
  and caller-to-instantiation call sites in `template_inst_calls`. Callback
  parameter behavior evidence in `callback_param_evidence` reuses the same
  instantiation USRs and belongs to the fact subject (function symbol,
  instantiation USR), with the empty instantiation as the parent node shared
  by all instantiations; the caller-side callback handoff fact table
  `callback_handoff_sites` uses the same subjects, subject to subject with
  the evidence table. Queries
  (`callees`, `callers`, `context`) accept both primary template names
  (returning the untruncated union across all instantiations with a
  first-line template note and a `template` JSON object) and `Name<Args>`
  (splitting at depth-0 angle brackets and matching instantiations via
  lexical token normalization, returning only that instantiation's callees or
  callers and listing known instantiations on mismatch); depth-1 caller rows
  also carry instantiation annotations. Every instantiation has a display of
  its own: function templates and member function templates alike carry
  their own template arguments (`blend<int>`, `Plain::tmpl_member<double>`,
  `Box<int>::tmpl_member<int>`, extracted via lexical tokenization of the
  engine's terse declaration print), and the first-line note hands out a real
  known instantiation, so following it always matches.
- Single shared instantiation walker and budget: extraction and analysis both
  invoke the single walker in `cg.clang.capi.instwalk` (seed discovery,
  primary-template folding, deduplication, breadth-first drain order, and the
  per-TU walk budget all live in that one implementation) and supply only
  their per-instance / per-body-call callbacks, so both stages observe the
  exact same set, order, and truncation boundary of instantiations.
  Declaration-only instantiations without a body definition are neither queued
  nor recorded. An instantiation truncated by the budget has its body walked
  by neither stage — it yields no evidence and leaves no virtual call site or
  dispatch edge in the analysis stage, as if the source file had no
  instantiation. Known boundary: with the head cache enabled, extraction
  replays cached header partitions and skips seed scanning inside those
  headers while analysis still scans them, so the two stages do not discover
  the same instantiations inside cache-hit headers (the head cache is off by
  default).
- When one template call site is instantiated with several argument types
  into different virtual methods, `call_sites` keeps an independent row per
  target virtual method keyed by `(caller_id, file_id, line, col, callee_key)`
  rather than merging distinct virtual targets into one row (each row keeps
  its own callee columns, independent of the order instantiations were stored
  in, so both compile-database orders and incremental runs equal a full
  rebuild). Only instantiations resolving to the same target virtual method
  merge their static receiver type sets (`receiver_static`) on that row; when
  instances are added, shrink, or vanish, each target virtual method's row is
  recomputed or deleted independently.

## 7. Threading stance

Indexing parses in parallel, stores serially:

- a worker pool (`std::jthread`, `--jobs N`, default auto =
  `min(cores-2, 12)`) runs the pure per-TU extraction; each worker owns its
  own `CXIndex` and `CXTranslationUnit` lifecycle (libclang: neither may
  cross threads), and every `CXString` is materialized into `std::string`
  on the owning thread inside `cg.clang`/`cg.extract`, so only plain
  `TuExtract` data leaves a worker;
- jobs are handed out longest-first (main-file size) — the corpus
  distribution is heavy-tailed and the biggest TU must start first;
- all DB writes happen on the calling thread after the pool joins, in
  compile-db order, inside the single batched transaction — the stored rows
  are identical to a serial run for any worker count (a ctest pins this);
- SQLite is compiled threadsafe=1 (verified) and opened WAL; a future
  multi-reader query path needs no schema change.

## 8. Third-party wiring (3rdParty/CMakeLists.txt)

Reference-project function style (per-package `_cpm_add_*` / `_config_*` functions,
STATUS messages, static minimal configs, pins), CPM form. The top-level
CMakeLists does, in order: `cmake_minimum_required(3.28)` → the
version-conditional `CMAKE_EXPERIMENTAL_CXX_IMPORT_STD` gate (§10.1) →
`project(cpp-code-graph LANGUAGES C CXX)` (C needed by yyjson) → C++23 globals
→ CPM bootstrap (cache at `.cpm-cache`, already warm) → `add_subdirectory(3rdParty)`
→ `add_subdirectory(src)` → `include(CTest)` + tests.

```cmake
# 3rdParty/CMakeLists.txt — sketch; the full proven recipes live in the
# committed 3rdParty/CMakeLists.txt itself
set(GITHUB_MIRROR_URL "https://github.com" CACHE STRING "GitHub prefix override")

# System libs resolve through the ADAPTIVE discovery policy (section 8.6):
# compiler-derived root -> standard find_* search -> CCG_*_ROOT override
# (which wins when set) -> FATAL_ERROR naming the override. Sketch:

function(_config_sqlite3)               # system sqlite3 STATIC (user decision)
    # Raw file name beats find_package(SQLite3): the find module resolves
    # libsqlite3.dll.a on this MinGW-style toolchain (probe-measured).
    set(CCG_SQLITE3_ROOT "" CACHE PATH "sqlite3 prefix override")
    set(CG_SQLITE3_ROOT "" CACHE PATH "deprecated alias of CCG_SQLITE3_ROOT")
    # override set -> search ONLY under it; else CCG_TOOLCHAIN_ROOT (derived
    # from CMAKE_CXX_COMPILER) with NO_DEFAULT_PATH, else plain find_*.
    # Still not found -> FATAL_ERROR naming CCG_SQLITE3_ROOT.
    # sqlpp23's own find_package(SQLite3) picks these cache entries up:
    set(SQLite3_INCLUDE_DIR "${SQLITE3_INCLUDE_DIR}" CACHE PATH "" FORCE)
    set(SQLite3_LIBRARY "${SQLITE3_STATIC_LIBRARY}" CACHE FILEPATH "" FORCE)
    add_library(cg_sqlite3 INTERFACE); add_library(cg::sqlite3 ALIAS cg_sqlite3)
    target_include_directories(cg_sqlite3 INTERFACE "${SQLITE3_INCLUDE_DIR}")
    target_link_libraries(cg_sqlite3 INTERFACE "${SQLITE3_STATIC_LIBRARY}")
endfunction()

function(_config_libclang)              # system libclang via import lib (NOT libclang.a!)
    set(CCG_LLVM_ROOT "" CACHE PATH "LLVM/libclang prefix override")
    set(CG_LIBCLANG_ROOT "" CACHE PATH "deprecated alias of CCG_LLVM_ROOT")
    # same chain; import lib candidates libclang.dll.a (MSYS2) / libclang.lib
    # (LLVM layout); CCG_LIBCLANG_BIN (bin dir of the found prefix) feeds the
    # test PATH prepend and the opt-in DLL-copy closure.
    add_library(cg_libclang INTERFACE); add_library(cg::libclang ALIAS cg_libclang)
    target_include_directories(cg_libclang INTERFACE "${LIBCLANG_INCLUDE_DIR}")
    target_link_libraries(cg_libclang INTERFACE "${LIBCLANG_IMPLIB}")
endfunction()

# CPM packages — call order matters (pfr target must exist before cpp_yyjson
# validates CPPYYJSON_PFR_TARGET). Pins and OPTIONS verbatim below
# (all proven GREEN on this machine):
#   pfr        boostorg/pfr            boost-1.92.0                       -> Boost::pfr
#   yyjson     ibireme/yyjson          0.13.0 (static, tests/doc/misc/fuzzer OFF)
#   cpp_yyjson BombaxCeiba/yyjson-cpp  2ed9d20e485a5040e64165b8990ed0682dce458c (GIT_SUBMODULES "",
#              GIT_SHALLOW FALSE, CPPYYJSON_PFR_TARGET=Boost::pfr, CPPYYJSON_USE_STD_FORMAT=ON, test/bench OFF)
#   sqlpp23    rbock/sqlpp23           0.70
#              (BUILD_SQLITE3_CONNECTOR=ON, BUILD_WITH_MODULES=ON -> import sqlpp23.core / sqlpp23.sqlite3)
#   tree-sitter        tree-sitter/tree-sitter          v0.27.1 (DOWNLOAD_ONLY; lib/src/lib.c -> cg::treesitter)
#   tree-sitter-bash   tree-sitter/tree-sitter-bash     v0.25.1 (DOWNLOAD_ONLY; src/parser.c + src/scanner.c -> cg::treesitter_bash)
#   pcre2      PCRE2Project/pcre2 release archive pcre2-10.49 (URL + SHA256; static pcre2-8-static -> cg::pcre2, no JIT)
#   xxhash     Cyan4973/xxHash          v0.8.4 (DOWNLOAD_ONLY; xxhash.c -> cg::xxhash)
# All: SYSTEM YES, EXCLUDE_FROM_ALL YES; the git ones GIT_SHALLOW TRUE (cpp_yyjson: FALSE),
# URLs "${GITHUB_MIRROR_URL}/<org>/<repo>.git"

_config_sqlite3()
_config_libclang()
_cpm_add_pfr()
_cpm_add_yyjson()
_cpm_add_yyjson_cpp()
_cpm_add_sqlpp23()
_cpm_add_treesitter()
_cpm_add_treesitter_bash()
_cpm_add_pcre2()
_cpm_add_xxhash()
```
Consumption rules (single-owner, GMF include sites):

- `cg_core` links `cg::sqlite3`, `cg::libclang`, `sqlpp23::sqlite3_module`
  (drags `sqlpp23::core_module`), `cpp_yyjson::cpp_yyjson`, `cg::pcre2`
  (PCRE2 10.49, static library, interpreter tier without JIT; the target
  publishes the header directory and the static-link macro), and `cg::xxhash`
  (xxHash v0.8.4, static library; upstream keeps its build manifest under
  `build/cmake` with none at the repository root, so the package manager only
  downloads and the wiring script compiles `xxhash.c` itself, publishing the
  header directory through the target).
- sqlpp23 is imported DIRECTLY (`import sqlpp23.core; import sqlpp23.sqlite3;`)
  — proven on this toolchain; no wrapper .ixx needed. Raw DDL/PRAGMAs go
  through the connection call operator `db(R"(...)")`; hand-written schema
  structs use the macro-only header in the GMF (exactly sqlpp23's own
  module-test pattern). Gotchas that are LAW (probe-hit): `std::int64_t` not
  `int64_t`; select results stored non-const; `order_by(col.asc())`.
- sqlite3.h is included in the global module fragments of the six
  `cg.db.store` family units `cg.db.store.statements`, `cg.db.store.core`,
  `cg.db.store.base`, `cg.db.store.symbols`, `cg.db.store.sidecaches` and
  `cg.db.store.lease` plus the four units `cg.db.native`,
  `cg.db.hookjournal.connection`, `cg.msbuild.wrap` and
  `cg.msbuild.pipeline.wraplog` — ten units in all (and of the handle,
  schema-mirror, hookjournal, hookjournal.raw and hook.lookup.journal
  test units). Macros do not cross module boundaries, so a unit that uses
  the SQLITE_OPEN_* flag macros or the result code macros has to include it
  itself; within the `cg.db.store` family whichever unit's code names a
  sqlite interface or macro includes it itself (the statement-table unit
  uses the flag macros only; the facade and the other six layer units do
  not include it).
  Five units of the `cg.db.store` family additionally call sqlite3 C API
  functions directly (preparing, binding and running prepared statements,
  statement tracing): the implementation structure, the chain head, symbols,
  bypass caches and leases; they belong, with `cg.db.native`, to the SQLite
  wrapper units of the wrapper-unit list, and `cg.db.native` is the wrapper
  in that list that serves other units needing hand-written statements.
  `cg.db.hookjournal.connection` uses only the
  flag and result-code macros and runs its statements through `cg.db.native`,
  `cg.msbuild.wrap`
  additionally runs raw SQL statements and calls `sqlite3_busy_timeout`, and
  `cg.msbuild.pipeline.wraplog` only calls `sqlite3_busy_timeout`. The only
  flags used under src are `SQLITE_OPEN_READWRITE` and
  `SQLITE_OPEN_CREATE`.
- yyjson-cpp is reachable only through `cg.util.json`'s facade.
- PCRE2 is reachable only through `cg.util.pcre2`'s re-exports; only
  `cg.util.regex` and its test import that unit.
- xxHash is reachable only through the `cg.util.xxhash` facade: the library
  header appears only in that unit's global module fragment, the library
  functions and types are invisible to importers, and the facade exposes the
  seed-zero lookup functions (the 64-bit one also has an overload taking text
  directly) plus one seeded 64-bit function reserved for the analysis
  snapshot's whole-file digest.
- libclang is reachable only through `cg.clang.capi` exports.
- SQLite 3.54.0 amalgamation is a DOCUMENTED upgrade path only — do not
  wire it in v1.

### 8.5 cmake/CcgUtils.cmake

```cmake
function(ccg_add_modules target base_dir)          # append .ixx files as one PUBLIC module file set
    target_sources(${target} PUBLIC FILE_SET CXX_MODULES
                   BASE_DIRS ${base_dir} FILES ${ARGN})
endfunction()

function(ccg_add_dir_modules target dir)            # for per-directory manifests src/<layer>/modules.cmake: names relative to dir; add new units to their layer's manifest
    ccg_add_modules(${target} "${CMAKE_CURRENT_SOURCE_DIR}" ${dir}/${ARGN})
endfunction()

function(ccg_module_target target)                 # C++23 + import std, once per module-owning target
    set_target_properties(${target} PROPERTIES CXX_MODULE_STD ON)
    target_compile_features(${target} PUBLIC cxx_std_23)
endfunction()

# Toolchain derivation (section 8.6 step 1) — computed at include time:
get_filename_component(CCG_TOOLCHAIN_BIN "${CMAKE_CXX_COMPILER}" DIRECTORY)
get_filename_component(CCG_TOOLCHAIN_ROOT "${CCG_TOOLCHAIN_BIN}" DIRECTORY)

function(ccg_add_test name)                        # test exe: links cg_core + harness, PATH for runtime DLLs
    add_executable(${name} ${ARGN} tests/test_harness.ixx)
    ccg_add_modules(${name} "${CMAKE_SOURCE_DIR}" ${ARGN} tests/test_harness.ixx)
    # ... link cg_core; then prepend the DERIVED bin dirs (libclang bin +
    # compiler bin, normally the same directory):
    #   ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${CCG_LIBCLANG_BIN};..."
endfunction()

option(CCG_COPY_RUNTIME_DLLS "Copy toolchain runtime DLLs beside built executables" OFF)
# ccg_toolchain_dlls(out) globs the closure from the resolved LLVM prefix
# (libclang.dll / libc++.dll by name, libLLVM-* / libxml2-* / libffi-* /
# libiconv-* by pattern; missing entries skip with a STATUS line).
# ccg_copy_dlls_after_build(target dll...) — proven POST_BUILD copy_if_different loop,
# used only when CCG_COPY_RUNTIME_DLLS=ON.
```
(Exact bodies live in the repo; the shapes above are the proven ones.)

### 8.6 Toolchain portability (discovery policy)

No build input or shipped binary contains a machine-absolute toolchain path
(pinned by the `ccg_portability_scan` ctest). Every toolchain location is
resolved through the same four-step policy:

1. **Derive from the compiler actually used.** Configure time:
   `get_filename_component(... ${CMAKE_CXX_COMPILER} DIRECTORY)` twice —
   the parent of the compiler's `bin/` is the toolchain root
   (`CCG_TOOLCHAIN_ROOT` in cmake/CcgUtils.cmake). This works for any
   MSYS2-style prefix (clang64/ucrt64/mingw64) and standard LLVM layouts;
   CMake resolves a PATH-named compiler (`"CMAKE_CXX_COMPILER": "clang++"`
   in CMakePresets.json) to its full path during `project()`. Run time:
   the directory of the loaded `libclang.dll` (Windows module API; the
   `windows.h` include lives in the global module fragment of
   `src/clang/clang.driver.ixx`), then a PATH search.
2. **Standard search fallback.** Configure time: plain `find_path`/
   `find_library`/`find_file` (no `NO_DEFAULT_PATH`) when step 1 gave no
   hit. Run time: first `clang++`/`clang` on `PATH`.
3. **Overrides win.** Configure time: cache variables `CCG_LLVM_ROOT`,
   `CCG_SQLITE3_ROOT` (empty default; when set ONLY they are searched —
   no silent fallback to a different installation; `CG_LIBCLANG_ROOT` /
   `CG_SQLITE3_ROOT` keep working as deprecated aliases). Run time: env
   `CCG_LLVM_ROOT` or `ccg index --llvm-root DIR` — these locate the
   DRIVER, never raw include paths.
4. **Loud failure.** Still unresolved → actionable error naming the
   override variables (configure: `message(FATAL_ERROR)`; run time: a
   thrown error naming `CCG_LLVM_ROOT` / `--llvm-root`). Never a hardcoded
   absolute path, never silent success with a wrong guess.

Run-time include knowledge comes from **interrogating the driver**, not
from literals: `clang++ -print-resource-dir` for the resource dir, and the
stderr block between `#include <...> search starts here:` / `End of search
list.` of `clang++ -E -v -x c++ -` (and `-x c`) for the default include
search order of THIS installation. That reported list feeds
`fallback_argv()` (verbatim, in reported order) and the `driver_supplement`
implicit-include injection (minus the resource-include entry, which the
`-resource-dir` flag carries). The result is cached for the process
lifetime.

**Machine-local compiler escape hatch.** CMakePresets.json resolves the
compilers by PATH name. A machine that needs an explicit pin creates its
own `CMakeUserPresets.json` next to the project root (never committed;
CMake merges it automatically) overriding just the compiler cache
variables:

```json
{
  "version": 6,
  "configurePresets": [
    {
      "name": "clang-dev-local",
      "inherits": "dev",
      "cacheVariables": {
        "CMAKE_C_COMPILER": "C:/opt/LLVM/bin/clang.exe",
        "CMAKE_CXX_COMPILER": "C:/opt/LLVM/bin/clang++.exe"
      }
    }
  ]
}
```
`cmake --preset clang-dev-local` then configures with that toolchain; the
configure-time discovery follows it automatically (step 1 derives the root
from the pinned compiler), and `CCG_LLVM_ROOT`/`CCG_SQLITE3_ROOT` remain
available when headers/libs live elsewhere.

### 8.7 AddressSanitizer switch (CCG_USE_ASAN, cmake/CcgAsan.cmake)

The sanitizer is a reference-style build option (the use-ASAN idiom), never
a preset flag; no flag is ever written into a cache `CMAKE_*_FLAGS` entry
or the toolchain. One three-state cache STRING is resolved once at
configure time:

| `CCG_USE_ASAN` | meaning |
|---|---|
| `''` (default) | AUTO — enabled iff one of `CCG_ASAN_CONFIGS` is being built. Single-config: `CMAKE_BUILD_TYPE` compared case-insensitively; multi-config: any of the generator's configuration set. |
| `ON` | force enabled (still only for the `CCG_ASAN_CONFIGS` configurations). |
| `OFF` | force disabled (the `clang-dev` preset pins this: the fast iteration tree stays sanitizer-free; `cmake --preset clang-dev -DCCG_USE_ASAN=ON` overrides the pin). |

`CCG_ASAN_CONFIGS` (default `Debug`) is the instrumented set and the
documented escape hatch: `cmake -G "Ninja Multi-Config" -DCCG_ASAN_CONFIGS="Debug;Release"`
also instruments Release; a forced `CCG_USE_ASAN=ON` alone never widens the
set (a multi-config ON tree still instruments only Debug unless the list is
extended, and a single-config ON tree whose build type is not listed gets a
loud WARNING instead of a silently uninstrumented "sanitized" build).

Compile-flag transport: the
flags are APPENDED to the per-config `CMAKE_CXX_FLAGS_<CONFIG>` variables
for exactly the `CCG_ASAN_CONFIGS` entries while the switch is active —
the configure-time scope keeps them out of every cache entry, preset and
toolchain. They originally rode `$<$<CONFIG:Debug>:...>` genexes on the
project targets, but CMake 4.4's synthesized per-consumer module-BMI
targets (`<provider>@synth_N`, built for `std.ixx` and the sqlpp23 module
interfaces consumed across directories) capture the consuming target's
`COMPILE_OPTIONS` in a configuration-less context where the genex
mis-evaluates TRUE, leaking `/fsanitize=address` onto 6 synthesized BMI
rules in the Release/RelWithDebInfo ninja files (measured). The generator expands the flag VARIABLES per
configuration even inside synthesized rules, restoring the guarantee:

```cmake
set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} -fsanitize=address -fno-omit-frame-pointer")
target_link_options(t   PRIVATE $<$<CONFIG:Debug>:-fsanitize=address>)  # clang executables
```

so in a multi-config tree (Ninja Multi-Config) ONLY the listed
configurations are instrumented and Release artifacts contain no `__asan`
symbols. Scope side effect of the variable transport: every C++ target of
the tree is compiled with the flags (third-party C++ included; C targets
like the sqlite/yyjson amalgamations are untouched) — deeper coverage than
the old project-targets-only scope, and those module BMIs were already
instrumented through the synthesized-rule leak. `ccg_module_target()`
(cmake/CcgUtils.cmake) still calls `ccg_asan_target()` for every project
target for the LINK side: clang executables get the sanitizer at link time
plus the runtime-DLL copy below; MSVC executables need nothing per target.
Presets carry no sanitizer flags at all: the `clang-dev-asan`
preset pins no switch and lets AUTO instrument the Debug configuration of
its Ninja Multi-Config tree (`cmake --build --preset clang-dev-asan` builds
that configuration); `clang-dev` pins `CCG_USE_ASAN=OFF` (a switch state,
not a flag — flags come only from the option logic above).

Runtime DLL: instrumented executables link the ASAN runtime dynamically
(`libclang_rt.asan_dynamic-x86_64.dll` on this ABI). It is discovered
through the section 8.6 policy with the compiler first: the compiler's bin
dir (MSYS2-style prefixes ship it there), then
`lib/clang/<version>/lib/windows|bin` under the compiler prefix, then the
`CCG_LLVM_ROOT` override prefix as an ADDITIONAL root — the override can
never shadow the compiler's own runtime, because the runtime ABI must match
the compiler that instruments the code. A missing DLL is a WARNING, never
fatal (PATH remains the dev fallback). When found, it is copied POST_BUILD
beside every instrumented executable (same `copy_if_different` mechanism as
`ccg_copy_dlls_after_build`, config-guarded with the same `$<CONFIG:...>`
genex + `COMMAND_EXPAND_LISTS`, so building a clean configuration of a
multi-config tree copies nothing).

**Known third-party interaction (justified mitigation, probe-measured).**
Under ASAN, libclang's SEH crash recovery intercepts the ASAN
runtime's benign first-chance access violations (its lazy shadow-page
commits) and misreports them as `CXError_Crashed` ("libclang: crash detected
during parsing") — an artifact of the uninstrumented `libclang.dll` running
inside an instrumented process, not a project memory error (no ASAN report
is ever produced; cdb shows the swallowed exception is the ASAN runtime's
own shadow write, and the same parse succeeds with recovery off).
Instrumented test runs therefore set
`LIBCLANG_DISABLE_CRASH_RECOVERY=set:1` via the test
`ENVIRONMENT_MODIFICATION` (cmake/CcgUtils.cmake `ccg_test_path_mods`,
applied only while `CCG_USE_ASAN` is active); ASAN's own exception handler
still processes those AVs.

**Generator limitation (probe-measured).** The multi-config case
proven for this project is `Ninja Multi-Config`, matching the Ninja-family
constraint of the `import std` modules build. A plain Visual Studio
generator probe (`cmake -G "Visual Studio 17 2022"`) fails on this machine
before any module question, with
`Generator "Visual Studio 17 2022" could not find any instance of Visual
Studio.` — no VS instance is installed; the Ninja family remains the only
supported generator family here regardless.

### 8.8 clang-tidy gate (`tidy` target, cmake/CcgTidy.cmake)

The check set lives in `.clang-tidy` at the source root, adapted from a peer
project's configuration (the only adaptation: `HeaderFilterRegex` matches this
tree's `cpp-code-graph/(src|tests)/` instead of that project's source dirs —
third-party and run-history/build trees never match). One command runs it over every project
module unit (`src/**/*.ixx`, `tests/*.ixx`) through the build tree's
`compile_commands.json`:

```
cmake --build --preset clang-dev --target tidy
```
The target first rebuilds every module-owning target (`cg_core`, `ccg`, the
test executables — tracked by `ccg_module_target` as the `CCG_MODULE_TARGETS`
global property) because clang-tidy reads the BMIs those targets produce when
it parses the module units; the runner (cmake/ccg-tidy.cmake) then invokes one
clang-tidy with `-p <build dir>` and FAILS the target on any project-code
finding (clang-tidy itself exits 0 for plain warnings), with a per-check
summary. clang-tidy 23 parses named-module units natively in this mode: the
compile database's per-unit `@<unit>.modmap` response files carry the
`-x c++-module` + `-fmodule-file=` flags, so `import std;`, project modules
and sqlpp23 module BMIs all resolve (`-extra-arg=-Wno-unused-command-line-
argument` suppresses the driver noise `-fmodule-output` makes in syntax-only
mode). Dependency re-analysis is deduplicated by the runner.

Binary discovery follows the section 8.6 policy in the ASAN-runtime variant:
the compiler's own bin dir first, default search, then the `CCG_LLVM_ROOT`
override's bin as an additional hint — the compiler prefix always wins
because BMIs are version-locked (a clang-tidy from another LLVM build cannot
read this compiler's .pcm files); pre-seeding `CCG_CLANG_TIDY_EXECUTABLE`
skips the search. Runs are SERIAL by design: this toolchain's clang-tidy
(23.1.3) has no native `-j` worker option (probed: rejected with "Did you
mean '-h'?"), and the shipped `run-clang-tidy` wrapper would add a python
dependency to the gate.

## 9. DLL runtime strategy and the per-db LLVM engine

Proven facts: any real C++ exe needs exactly
`libc++.dll` (1.55 MB, the msys2 clang64 bin dir) beyond OS components;
sqlite3 is linked STATIC (zero sqlite DLL imports — verified at the
import-table level). **ccg.exe does not import libclang at all**
(design ruling): the LLVM engine — the libclang whose PARSING produced
a database — is a per-db worldview and is RUNTIME-LOADED (cg.clang.loader:
`LoadLibraryExW(..., LOAD_WITH_ALTERED_SEARCH_PATH)` on Windows /
`dlopen(RTLD_NOW|RTLD_LOCAL)` on POSIX) through the clang-c dispatch table
in cg.clang.capi (zero direct clang-c calls anywhere else; the import
table of every exe verifies the absence).

- Engine resolution order: the db's `llvm-path` config (`ccg config set
  llvm-path <prefix-or-libclang-file>`), then `--llvm-root`, then
  `$CCG_LLVM_ROOT`, then default discovery — the clang driver on PATH
  names the toolchain, whose root provides `libclang.dll`/`libclang.so`
  (beside the driver and under `bin/` or `lib/`; PATH entries may carry
  a trailing separator or dot). A configured root that resolves
  to nothing, or a library that fails to load, is an actionable error
  naming the knobs — never a silent fallback to another engine.
  `--llvm-root` is a SESSION override that applies only when the db pins
  no engine: a db's `llvm-path` always outranks the flag, and a flag
  that loses to the pin is announced with a note (a habit flag must not
  silently re-worldview a deliberately pinned db).
- The supplement driver follows the engine (one worldview = one
  installation): driver resolution anchors on the LOADED library's
  location first — its directory, then the installation prefix for the
  `bin/` and `lib/` layouts — and only then falls back to
  `$CCG_LLVM_ROOT` and PATH (fallbacks that exist for engine-only
  layouts, e.g. a lone `libclang.dll` with no driver beside it). The
  `--llvm-root` override steers the driver only when the flag actually
  selected the engine; the supplement never silently describes a
  different installation than the one parsing. Two ordering invariants
  keep that true on every path (audited): the engine is
  resolved and loaded BEFORE the first driver consumer in the run —
  including the self-build's per-TU baseline vectors, which are built
  from the pinned/flag-selected engine's own driver — and the
  driver cache in cg.clang.driver is keyed to
  `loaded_clang_library_path()`, so an engine switch at rest (one
  process indexing several dbs, e.g. `ccg msbuild --all`) re-resolves
  the driver instead of serving the previous engine's supplement.
- Engine identity sits alongside the argv digest and the TU-set delta as
  the THIRD PILLAR of index freshness: every index run records the
  resolved library path + the loaded engine's version string in meta
  (`llvm_engine_path`, `llvm_version`); a run whose resolved engine
  differs in EITHER value force-fulls (worldview change). A pre-feature
  db has no recorded identity — unknown engine — so the first run after
  the upgrade re-parses once, then records.
- Lifecycle: the first `cg.clang::Index` (or the explicit CLI load)
  resolves + loads. The library handle is first owned by the `Library`
  object on the load path and hands over ownership explicitly — into the
  engine state — only after every step succeeded; a load that fails on the
  way is unloaded by that object's destructor. From then on the handle
  stays mapped for the PROCESS lifetime —
  deliberately never freed, because libclang's static initializers
  install process-global crash-recovery state (a vectored SEH handler on
  Windows) that FreeLibrary/dlclose does not retract: a measured
  load/unload/reload cycle segfaults the next parse with crash recovery
  enabled and is green only with `LIBCLANG_DISABLE_CRASH_RECOVERY=1`.
  Switching engines mid-process is refused while Index objects are alive;
  a switch at rest keeps the previous handle mapped (its handler entry
  keeps pointing into mapped code, so multiplicity is harmless).
- Strategy for the REST of the runtime: **PATH for dev, opt-in copy for
  packaging.**
  - Dev builds, ctest, and workflow shells rely on the toolchain bin dir
    (e.g. the msys2 clang64 bin dir) already being on PATH (verified in the
    workflow environment). Test registration additionally prepends it via
    `ENVIRONMENT_MODIFICATION` so ctest is robust regardless of the
    invoking shell — this also feeds default engine discovery.
  - `CCG_COPY_RUNTIME_DLLS=ON` (default OFF) enables the POST_BUILD
    `copy_if_different` of ccg's OWN runtime (`libc++.dll` and friends)
    beside each exe for a shippable, standalone `ccg.exe` — never on by
    default. The former ~194 MiB libclang.dll + libLLVM-* closure is
    deliberately NOT copied anymore: the engine is resolved per database,
    never through files beside the executable.
  - The ASAN runtime DLL is the one standing exception (section 8.7):
    whenever `CCG_USE_ASAN` instruments a build, the ~0.6 MiB
    `libclang_rt.asan_dynamic-x86_64.dll` is always copied beside every
    instrumented executable (config-guarded), because without it the
    loader kills the process at startup before PATH-based lookup can help.
  - sqlite3 stays static in both modes (user decision + economy).
  - Escape hatch kept in the docs, not wired: `-static-libstdc++`
    collapses libc++ into the exe if a fully self-contained artifact is
    ever wanted.

### Crash dump guard (process-wide)

The first line of `main` (before any ccg initialization) reads
`CCG_CRASH_DUMP_DIR` once: only a non-empty value arms the full crash
callback set — zero config means zero behavior change; with the variable
unset, crash behavior is bit-for-bit identical to an uninstrumented
build. Arming includes: dbghelp preloading (loading it at crash time
crosses the loader lock with a possibly corrupt heap), a resident dump
thread, `SetUnhandledExceptionFilter` (the primary interception layer),
`signal(SIGABRT)` plus `std::set_terminate` (the only exit of the abort
family and the terminate double-peg), and `SetThreadStackGuarantee` on
the main thread; MSVC additionally hooks the pure-virtual and UCRT
invalid-parameter handlers (the latter defaults to fail-fast when not
hooked). The crash-shape matrix passes on both builds, MSVC and clang64
(the LLVM-mingw toolchain produces a plain Win32 binary with no POSIX
emulation layer) — see the ccg_crashdump_matrix gate under tests/.
The matrix coverage includes the MSVC Debug configuration: the Debug
CRT's `abort()` raises a modal message box by default, so the installer
must clear both the `_CALL_REPORTFAULT` and `_WRITE_ABORT_MSG` behavior
bits for abort to reach the SIGABRT handler silently; for the same
reason the invalid-parameter validation first emits an `_CRT_ASSERT`
report that defaults to a modal box and must be rerouted to a
non-modal channel.

- **Why a dedicated dump thread**: at stack overflow the crashing thread
  is left with a gutted stack — probes measured that writing the dump
  in place on the crashing thread (including the dbghelp-preload and
  stack-guarantee-reserve rescues) left nothing but 0-byte files five
  runs in a row; switching to "the crashing thread signals one event, a
  resident thread with an intact stack writes the dump" turned that
  into ten-for-ten — the same architecture as CrashPad/Breakpad. The
  crashing thread's handler is pared down to a few system calls (an
  atomic gate + `SetEvent`); a 30-second ack ceiling prevents zombie
  processes if the write ever wedges; concurrent crashes converge on
  the atomic gate — a multi-thread same-second crash produces exactly
  one dump (measured across a ten-run multiav race). The process then
  terminates via `TerminateProcess` with the original exception code,
  so exit-code semantics match the uninstrumented build.
- **Interceptable surface (honestly bounded, never oversold)**: caught —
  access violations, stack overflow, heap corruption (0xC0000374),
  uncaught C++ exceptions (0xE06D7363), abort, pure virtual calls, UCRT
  invalid parameter (requires the handler; without it the shape belongs
  to fail-fast); not caught — the fail-fast family (`__fastfail` /
  `RaiseFailFastException`, MSVC stack-cookie check failures), which by
  Windows design bypass every user-mode callback (measured: even a
  vectored exception handler cannot see them), exit codes
  0xC0000409/0xC0000602. Exit-code note: most shapes terminate with the
  original system exception code, but pure virtual calls and UCRT
  invalid-parameter have no system exception code of their own — those
  two terminate with distinguishable application-defined codes,
  0xE0000002 (pure virtual) / 0xE0000003 (invalid parameter).
- **Boundary with the existing recovery layers**: first-chance hardware
  faults swallowed inside cg.util.guard's run_guarded frames never reach
  the process-wide filter (no false dumps); stack overflow is not on
  that whitelist and propagates through (correctly dumped); libclang's
  vectored recovery layer swallows exceptions only inside PARSE contexts
  and passes them through outside — zero conflict.
- **Complement to system-level WER**: WER LocalDumps takes the kernel
  path and can capture the fail-fast family (the part user mode cannot);
  this mechanism captures everything else without depending on machine
  configuration. The two coexist without conflict: this mechanism
  terminates with the original exception code after writing the dump —
  the exception has been handled, so WER never engages for the same
  crash.
- **Crash-time write discipline**: handlers and the write path use only
  system APIs plus static/stack buffers (the CRT heap may already be
  corrupted by the heap-corruption shape; std::string/malloc are
  banned); the dump file is named `ccg-<pid>-<yyyymmdd>-<hhmmss>.dmp`
  (pid + second-resolution timestamp keeps concurrent processes from
  colliding); the directory is created level by level; a write failure
  reports GetLastError on stderr.
- **ASAN builds**: the ASAN interceptor reports and terminates before
  this mechanism ever sees the fault — under ASAN this mechanism most
  likely collects nothing; ASAN's own report is the diagnostic material.

## 10. Rulings and deviations

1. **CMake is 4.4.4, not 4.2.1** (probe-measured). The import-std gate UUID
   must be chosen version-conditionally BEFORE `project()`:

   ```cmake
   if(CMAKE_VERSION VERSION_GREATER_EQUAL 4.3)
       set(CMAKE_EXPERIMENTAL_CXX_IMPORT_STD "f35a9ac6-8463-4d38-8eec-5d6008153e7d")
   else()
       set(CMAKE_EXPERIMENTAL_CXX_IMPORT_STD "d0edc3af-4c50-42ea-a356-e2862fe7a444")
   endif()
   ```

   The `(experimental)` configure warning that follows is expected noise.
   Per-target `CXX_MODULE_STD ON` + explicit `CMAKE_CXX_STANDARD 23` +
   `CMAKE_CXX_STANDARD_REQUIRED ON` remain mandatory.

2. **assert shim in `cg.util.json`**: `cpp_yyjson.hpp` uses `assert` ~70x
   without including `<cassert>`, and `import std;` cannot export macros. In
   the GMF of `util.json.ixx`, before the include, put

   ```cpp
   #ifndef assert
   #define assert(expr) ((void)0)   // no-op, matches NDEBUG builds
   #endif
   ```

   Third-party asserts stay disabled (release-equivalent behavior); NO
   `#include <assert.h>` anywhere in project code.

3. **Test fixtures are data, not sources.** Files under `tests/fixtures/**`
   are libclang parse INPUTS (classic `#include`-based C++ so they parse
   without `-fmodules`), never compiled by our build, never imported. The
   all-`.ixx` rule applies to code compiled into the project. Fixtures are
   committed as ordinary data files.

4. **`export int main()` inside `app.main`** is the proven pattern for a
   module-only executable (benign `-Wmain-attached-to-named-module`).

5. **No git, no writes outside the project tree**; `make`, if ever needed, is
   the msys2 usr/bin `make.exe` (still not on Git Bash PATH — measured twice).

6. **Libclang parse baseline** (per-TU baseline when a TU has no usable
   entry): `-std=c++23` plus the include search list the clang driver
   reports for this installation (`-E -v` stderr interrogation,
   section 8.6; discovered and cached at run time — never a baked path);
   resource dir from `-print-resource-dir`, added to replays only when a
   tree needs it. Primary strategy is verbatim compile_commands replay.
   This baseline is NOT a directory fallback scan: `ccg index` requires a
   compile database and errors out when none exists (C++ has no
   meaningful simple fallback; a wrong graph is worse than a missing
   one). The baseline only serves units routed away from replay in the
   self-build (e.g. cl-route module units) and the PCH shadow path.

7. **Per-file unique extraction is CLOSED — never plan it again.** A hybrid
   "light count pass over every TU, then extract symbols/edges once per
   unique file" was measured on 14 real TUs from four projects (same parse
   options, `DetailedPreprocessingRecord | KeepGoing`, 3 warm repeats +
   1 cold pass) and rejected. Measured cost of a full extraction simulation
   relative to `parse + extract`: 5.0% and 6.7% on two real reference
   corpora, 8.1% on ccg's own tree. The light pass itself costs 28% of that extraction warm
   and 33% cold while producing no graph data, so the best-case net saving
   is ≈ 0.64×E, i.e. 3–5% of index wall — paid for by changing
   `occurrences` semantics, whose correctness under conditional compilation
   cannot be proven. Parse is 92–95% of wall; effort belongs there (PCH
   support), not here. Module-heavy repos (parse served from BMIs, extraction
   52% of wall) are the one exception measured, and they do not justify the
   semantic risk either. If extraction work is ever revisited, the only
   admissible form is a `(file, offset)` cache for USR / spelling /
   type-spelling lookups that leaves occurrence counting untouched.

## 11. Testing strategy

- One test executable per layer (`cg_test_*`), each a module-only exe with
  `export int main()` driving `cg.test.harness`. ctest via presets.
- Pure layers (util, db with `:memory:`, extract on fixtures, graph on seeded
  stores, cli parse/render) are unit-tested directly; the end-to-end path is
  tested by ctest `add_test` invocations of the real `ccg.exe` (argument
  lists, `PASS_REGULAR_EXPRESSION`, `WILL_FAIL` for exit-1 cases).
- Fixture mini-project (M3, classic C++ data files): a small header/source
  tree exercising every v1 node kind and edge type, including a cross-file
  call requiring tier-1 resolution, an overload pair, a virtual override, a
  template + partial specialization, and an include cycle kept in a SEPARATE
  fixture directory so normal fixtures stay acyclic.
- The reference corpus (read-only!) is the M3/M4 scale smoke: index a subset
  (e.g. one directory's TUs) manually; full ~660-TU indexing is an optional
  soak, never a CI gate.

## 12. Storage economy principles (full detail in SCHEMA.md)

Every repeated byte is interned (`str` table): names, qualified keys,
namespaces, file paths, include targets. Structured facts live in typed
columns, never JSON (JSON only for genuinely sparse per-kind payloads:
`param_types`, `template_params`). Enums are tiny INTEGER ids backed by
seeded lookup tables. Scoping relations (membership, namespace) are columns,
not edges. One edge row per distinct call site, deduplicated across TUs by
UNIQUE + occurrence counter. Row-count and byte budget for a 100k-LOC
codebase: see SCHEMA.md §6.
