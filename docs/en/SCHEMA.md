# cpp-code-graph v1 — SQLite Schema (ccg.db)

One file, one database, versioned by a `meta` row. All DDL below is executed
verbatim through the sqlpp23 connection call operator (`db(R"(...)")`) at
first open; `:memory:` databases get the identical treatment (tests).

## 1. Connection PRAGMAs (every open)

```sql
PRAGMA busy_timeout = 30000;    -- per-connection; FIRST statement of every open (it
                                -- must cover the WAL pragma and the bootstrap
                                -- writes too): SQLite's factory default
                                -- is 0 - a contended write fails instantly - so
                                -- every ccg writer queues behind concurrent lock
                                -- holders (realtime coordination transactions,
                                -- engine batches, external holders) instead of
                                -- dying "database is locked"; `ccg update` raises
                                -- it further (update-busy-timeout-ms)
PRAGMA journal_mode = WAL;      -- persistent property of the file; a no-op (returns
                                -- "memory") for :memory: databases
PRAGMA synchronous = NORMAL;    -- WAL-safe compromise; index writes are batched anyway
PRAGMA foreign_keys = ON;       -- per-connection; MUST be set on every open
PRAGMA temp_store = MEMORY;
```

`journal_mode`/`synchronous` are set once at open; `foreign_keys` and
`busy_timeout` are per-connection and re-armed by `GraphStore` on every
open (`busy_timeout` 30 s = the schema constant `default_busy_timeout_ms`;
the sqlpp23 sqlite3 connector has no timeout knob of its own, so the PRAGMA
is the only arming point).

## 2. Complete DDL

```sql
-- --------------------------------------------------------------- meta ----
-- Schema/versioning + index bookkeeping. Tiny, low-cardinality, read often:
-- plain TEXT key/value, not interned (interning 20 rows would cost more
-- than it saves), WITHOUT ROWID so the table IS its primary-key index.
CREATE TABLE meta (
    key   TEXT PRIMARY KEY,
    value TEXT NOT NULL
) WITHOUT ROWID;
-- Seeded rows:
--   schema_version = <current schema version (22)>  (bumped on incompatible
--                                 DDL change OR an extraction change that
--                                 alters rows for unchanged sources; see
--                                 section 4)
--   app_version    = <cg.util version string>
--   last_index_at = ISO-8601 UTC
--   project_root   = first indexed root, normalized forward-slash form
--   compile_db_path= path of the compile_commands.json that produced this db
--   llvm_path       = per-db LLVM engine config (`ccg config set
--                     llvm-path`); ABSENT = default resolution (the NULL
--                     side of the setting - $CCG_LLVM_ROOT, then PATH
--                     discovery; `ccg config unset llvm-path`)
--   llvm_engine_path= normalized path of the library that produced this db
--                     (recorded at every index run)
--   llvm_version    = version string of that engine (clang_getClangVersion
--                     at load time). Engine identity (path + version) is
--                     the third freshness pillar: an index run whose
--                     resolved engine differs from the recorded one in
--                     EITHER value force-fulls the database (worldview
--                     change; no migration involved - the keys simply did
--                     not exist before this feature, which itself counts
--                     as "unknown engine" against a non-empty db)

-- ---------------------------------------------------------------- str ----
-- THE string interning dictionary. Every repeated byte in the graph lives
-- here exactly once and is referenced by INTEGER id everywhere else.
CREATE TABLE str (
    id  INTEGER PRIMARY KEY,             -- rowid alias; ids never reused
    s   TEXT NOT NULL
);
CREATE UNIQUE INDEX str_s ON str(s);     -- upsert conflict target + exact lookup

-- ------------------------------------------------- kind lookup tables ----
-- ~16 rows total, seeded at creation. Makes SQL/JSON output self-describing
-- (stats joins, debugging) for a negligible, one-time cost.
CREATE TABLE symbol_kinds (
    kind_id INTEGER PRIMARY KEY,
    name    TEXT NOT NULL UNIQUE
);
INSERT INTO symbol_kinds (kind_id, name) VALUES
    (0, 'record'), (1, 'enum'), (2, 'enum_constant'),
    (3, 'function'), (4, 'method'), (5, 'constructor'), (6, 'destructor'),
    (7, 'field'), (8, 'variable'), (9, 'type_alias');

CREATE TABLE edge_types (
    type_id INTEGER PRIMARY KEY,
    name    TEXT NOT NULL UNIQUE
);
INSERT INTO edge_types (type_id, name) VALUES
    (0, 'calls'), (1, 'extends'), (2, 'overrides'),
    (3, 'type_alias'), (4, 'friend_of'), (5, 'specializes'),
    (6, 'uses'), (7, 'virtual_dispatch'), (8, 'callback_reg'),
    (9, 'indirect_calls');

-- --------------------------------------------------------------- files ----
-- One row per source/header file ever touched by the indexer. The path text
-- itself is interned (str); only the id is stored here.
CREATE TABLE files (
    file_id      INTEGER PRIMARY KEY,
    path_id      INTEGER NOT NULL UNIQUE REFERENCES str(id),  -- normalized abs path
    content_hash TEXT,                     -- SHA-256 hex (64 chars) of file bytes;
                                           -- NULL until the file has been hashed
    parse_status INTEGER NOT NULL DEFAULT 0,  -- 0 pending, 1 ok, 2 partial, 3 failed
    error_count  INTEGER NOT NULL DEFAULT 0,  -- libclang diagnostics severity>=error
    last_error   TEXT,                       -- one diagnostic string, inlined
                                           -- (single occurrence by construction)
    indexed_at   TEXT                        -- ISO-8601 of the last successful pass
);
CREATE INDEX files_pending ON files(parse_status) WHERE parse_status <> 1;

-- -------------------------------------------------------- fingerprints ----
-- Build-system freshness identity (schema v2, section 7): stat first
-- (mtime + size), sha256 as tiebreaker, per-TU compile-command digest.
-- One row PER (file, command digest): a file with several compile-db
-- entries (mixed configs in one db) carries one row per entry, each
-- checked against its own entry, so the duplicates stay fresh instead of
-- fighting over a single slot. mtime_ns holds std::chrono::file_clock's
-- native tick count - an opaque, platform-stable identity (the value only
-- ever compares against rows written on the same machine). cmd_digest is
-- the sha256 of the canonicalized replay argv (compiler token dropped,
-- response files expanded, include paths absolute); '' on non-main files.
-- A missing row means unverifiable, which means stale.
CREATE TABLE fingerprints (
    file_id    INTEGER NOT NULL REFERENCES files(file_id) ON DELETE CASCADE,
    mtime_ns   INTEGER NOT NULL,
    size       INTEGER NOT NULL,
    cmd_digest TEXT NOT NULL DEFAULT '',
    PRIMARY KEY (file_id, cmd_digest)
);

-- ------------------------------------------------------------ failures ----
-- PER-ENTRY failure identity (schema v7). Keyed by (file, cmd_digest), NOT
-- by file: one file may carry several compile-db entries (mixed configs)
-- and one entry failing must not poison a sibling that succeeds. The row
-- freezes the world state under which the attempt failed: main-file content
-- hash + stat, engine version token, module-feed generation (pcm stat +
-- producer compiler version + module output), extraction root set, and the
-- pre-failure include closure (`path\tmtime\tsize`, size -1 = absent).
-- The indexer retries the entry only when one of those changed (or --force
-- / an update seed names it, or a transient class's retry_after elapsed);
-- otherwise it skips without creating parse work, without dooming the
-- file's symbols and without seeding the include closure. A missing main
-- file never carries a failure row (reappearance must retry). Rows live and
-- die with their fingerprint rows.
CREATE TABLE failures (
    file_id         INTEGER NOT NULL REFERENCES files(file_id) ON DELETE CASCADE,
    cmd_digest      TEXT    NOT NULL,
    content_hash    TEXT    NOT NULL DEFAULT '',
    mtime_ns        INTEGER NOT NULL DEFAULT 0,
    size            INTEGER NOT NULL DEFAULT 0,
    engine_token    TEXT    NOT NULL DEFAULT '',
    feed_digest     TEXT    NOT NULL DEFAULT '',
    roots_digest    TEXT    NOT NULL DEFAULT '',
    failure_class   TEXT    NOT NULL DEFAULT '',
    failure_text    TEXT    NOT NULL DEFAULT '',
    deps_json       TEXT    NOT NULL DEFAULT '',
    attempts        INTEGER NOT NULL DEFAULT 1,
    first_failed_at TEXT    NOT NULL DEFAULT '',
    last_failed_at  TEXT    NOT NULL DEFAULT '',
    retry_after     INTEGER NOT NULL DEFAULT 0,  -- unix ms; transient only
    PRIMARY KEY (file_id, cmd_digest)
) WITHOUT ROWID;
CREATE INDEX failures_retry ON failures(retry_after) WHERE retry_after > 0;

-- ------------------------------------------------------------- symbols ----
-- Every definition-level symbol (and pure-virtual declarations). Scoping is
-- carried by COLUMNS, not edges: parent_id = enclosing record, ns_id =
-- interned namespace PATH string ('' at global scope) — no namespace nodes,
-- no HAS_METHOD/HAS_FIELD edges (DESIGN.md §4; saves one node class and one
-- edge class with zero query loss).
CREATE TABLE symbols (
    sym_id        INTEGER PRIMARY KEY,
    unique_key_id INTEGER NOT NULL UNIQUE REFERENCES str(id),
                  -- 'kind|ns|name|defining_file[|p<sig_hash>][|c]', built by the
                  -- ONE shared function in cg.extract.model. UNIQUE + UPSERT keep
                  -- sym_id STABLE across re-indexes (incremental replacement §7).
    kind_id       INTEGER NOT NULL REFERENCES symbol_kinds(kind_id),
    name_id       INTEGER NOT NULL REFERENCES str(id),   -- unqualified name
    ns_id         INTEGER NOT NULL REFERENCES str(id),   -- full namespace path ''
    sig_hash      INTEGER,          -- signed-64 reinterpretation of xxh3 (64-bit,
                                    -- seed 0) over the comma-joined type-skeleton
                                    -- spellings of the parameters (canonical
                                    -- structural encoding by
                                    -- cg::clang::arg_type_skeletons; top-level
                                    -- const/volatile of function parameters
                                    -- stripped, so _Bool/bool, an alias and its
                                    -- underlying type, a declaration and its
                                    -- definition agree). NULL for non-function-
                                    -- like kinds. Overload identity without
                                    -- storing signature text.
    file_id       INTEGER NOT NULL REFERENCES files(file_id) ON DELETE CASCADE,
    line          INTEGER NOT NULL, -- 1-based definition location
    col           INTEGER NOT NULL, -- 1-based
    parent_id     INTEGER REFERENCES symbols(sym_id) ON DELETE CASCADE,
                                    -- enclosing record for methods/fields/ctors/
                                    -- dtors/nested types; NULL otherwise
    flags         INTEGER NOT NULL DEFAULT 0,  -- bitfield, see §3
    param_types   TEXT,             -- JSON array of display spellings;
                                    -- function-like kinds ONLY. Display only:
                                    -- resolution reads sig_hash, never this
                                    -- column. Spelling as written in a C++ TU
                                    -- whenever any C++ TU observes the
                                    -- declaration (flags 0x800, from_cxx).
    template_params TEXT            -- JSON array; templates ONLY (sparse)
);
CREATE INDEX symbols_name   ON symbols(name_id);              -- query tier 1/2
CREATE INDEX symbols_file   ON symbols(file_id);              -- per-file purge
CREATE INDEX symbols_parent ON symbols(parent_id);            -- context / members

-- --------------------------------------------------------------- edges ----
-- Semantic relations between symbols. One row per DISTINCT SITE
-- UNIQUE(src,dst,type,site_file,site_line) — the reference project proved that
-- collapsing call sites into one (src,dst) row destroyed real data (7 call
-- sites of HandleError in one function collapsed to 1). 'first-seen' semantics
-- = the site columns themselves; occurrences counts how often the SAME site
-- was re-observed (other TUs including the same header, re-index passes).
CREATE TABLE edges (
    edge_id      INTEGER PRIMARY KEY,
    src_id       INTEGER NOT NULL REFERENCES symbols(sym_id) ON DELETE CASCADE,
    dst_id       INTEGER NOT NULL REFERENCES symbols(sym_id) ON DELETE CASCADE,
    type_id      INTEGER NOT NULL REFERENCES edge_types(type_id),
    site_file_id INTEGER NOT NULL REFERENCES files(file_id) ON DELETE CASCADE,
                 -- the file OWNING the reference site (call site, base-clause
                 -- line...). Edges are purged/re-extracted by this column.
    site_line    INTEGER NOT NULL,  -- 1-based line of the reference
    attrs        INTEGER NOT NULL DEFAULT 0,   -- bitfield, see §3
    confidence   REAL NOT NULL DEFAULT 1.0,    -- static calls are always 1.0;
                 -- virtual_dispatch edges use 1.0 / 0.7 / 0.4 / 0.0;
                 -- callback_reg uses 0.7; indirect_calls uses 0.8 (exact) /
                 -- 0.7 (candidate); other deferred edges (e.g. type_alias)
                 -- use 1.0 / 0.7
    occurrences  INTEGER NOT NULL DEFAULT 1,   -- UPSERT ... occurrences =
                 -- occurrences + 1 (excluded) on conflict
);
CREATE UNIQUE INDEX edges_site ON edges(src_id, dst_id, type_id, site_file_id, site_line);
-- edges_src was dropped in schema v7: edges_from already uses the
-- edges_site UNIQUE index's leftmost prefix (src_id), and every edge write
-- pays for one less B-tree. edges_dst stays (callers / upstream).
CREATE INDEX edges_dst ON edges(dst_id, type_id);   -- callers / upstream (impact)
CREATE INDEX edges_own ON edges(site_file_id);      -- per-file purge
-- edges_dispatch (partial index on type_id = 7) was folded into edges_type
-- in schema v19: the plain index covers it too. The partial index cost
-- nothing to maintain for any other edge type, so keeping both would have
-- charged double maintenance only on virtual_dispatch edges. edges_type
-- serves typed loads (extends/specializes graph load, dispatch evidence
-- scan, per-type counts); the price is one extra B-tree maintained on
-- every edge insert and delete (~1MB of database size per 100k edge rows),
-- buying indexed direct access for loads of any edge type.
CREATE INDEX edges_type ON edges(type_id);         -- typed loads (v19)

-- ------------------------------------------------------- dynamic dispatch ----
-- schema v11: derived analysis facts. Both tables are pure caches of
-- cg.analysis output and are rewritten per owning file (type_hints /
-- call_sites) or globally (virtual_dispatch edges) on every run that
-- rewrites anything. They never carry unique facts: --force rebuilds them.
CREATE TABLE type_hints (                 -- L0 fact or L2 param/return slot
    hint_id         INTEGER PRIMARY KEY,
    owner_id        INTEGER NOT NULL REFERENCES symbols(sym_id) ON DELETE CASCADE,
    var_id          INTEGER NOT NULL,   -- str id of the var name ('#ret' = return slot)
    file_id         INTEGER NOT NULL REFERENCES files(file_id) ON DELETE CASCADE,
    line            INTEGER NOT NULL,
    col             INTEGER NOT NULL,
    type_set        BLOB    NOT NULL,   -- int32 LE type ids, ascending, deduplicated
    source          INTEGER NOT NULL,   -- HintSource (see cg.analysis.model)
    confidence      INTEGER NOT NULL,   -- 0 high / 1 medium / 2 low / 3 fallback
    fallback_reason TEXT    NOT NULL DEFAULT '',
    param_index     INTEGER NOT NULL DEFAULT -1,
    related_var     TEXT    NOT NULL DEFAULT '', -- LocalCopy source
    related_key_id  INTEGER NOT NULL DEFAULT 0, -- str id of the ReturnFlow callee key (0 = none)
    UNIQUE(owner_id, file_id, line, col, var_id, source)
);
CREATE INDEX type_hints_owner ON type_hints(owner_id);
CREATE INDEX type_hints_file  ON type_hints(file_id);
CREATE INDEX type_hints_owner_var ON type_hints(owner_id, var_id);

CREATE TABLE call_sites (                 -- every project call site
    site_id         INTEGER PRIMARY KEY,
    caller_id       INTEGER NOT NULL REFERENCES symbols(sym_id) ON DELETE CASCADE,
    callee_id       INTEGER REFERENCES symbols(sym_id) ON DELETE SET NULL,
    callee_key      TEXT    NOT NULL DEFAULT '',
    callee_name     TEXT    NOT NULL DEFAULT '',
    callee_ns       TEXT    NOT NULL DEFAULT '',
    callee_parent   TEXT    NOT NULL DEFAULT '',
    callee_sig      INTEGER,
    callee_const    INTEGER NOT NULL DEFAULT 0,
    method_id       INTEGER REFERENCES symbols(sym_id) ON DELETE SET NULL,
    method_key      TEXT    NOT NULL DEFAULT '',
    is_virtual      INTEGER NOT NULL DEFAULT 0,
    qualified       INTEGER NOT NULL DEFAULT 0,  -- p->Base::f()/Base::f(): not dynamic dispatch
    indirect        INTEGER NOT NULL DEFAULT 0,  -- function/member pointer or dependent callee
    receiver_name   TEXT    NOT NULL DEFAULT '', -- variable, or field name when receiver_is_this
    receiver_is_this INTEGER NOT NULL DEFAULT 0, -- receiver_name is an implicit this->field
    receiver_owner_key TEXT NOT NULL DEFAULT '', -- declaring record of a field receiver
    static_type_id  INTEGER REFERENCES symbols(sym_id) ON DELETE SET NULL,
    file_id         INTEGER NOT NULL REFERENCES files(file_id) ON DELETE CASCADE,
    line            INTEGER NOT NULL,
    col             INTEGER NOT NULL,
    arg_types       TEXT    NOT NULL DEFAULT '[]', -- JSON array of arrays (dynamic clues only)
    arg_vars        TEXT    NOT NULL DEFAULT '[]', -- per-arg local/parameter names
    arg_call_keys   TEXT    NOT NULL DEFAULT '[]', -- per-arg @fn|... return-slot descriptors
    arg_targets     TEXT    NOT NULL DEFAULT '[]', -- per-arg function target keys (address-of / bare-name arguments)
    receiver_types  TEXT    NOT NULL DEFAULT '[]', -- static + dynamic keys
    receiver_static TEXT    NOT NULL DEFAULT '[]', -- declared static receiver type set, written by parse and judged at load
    -- callee_resolved is the independent "the called symbol itself resolved"
    -- fact; resolved is DISPATCH resolution (virtual only). Non-virtual and
    -- indirect sites therefore have callee_resolved=1/0 with resolved=0.
    callee_resolved INTEGER NOT NULL DEFAULT 0,
    resolved        INTEGER NOT NULL DEFAULT 0,
    confidence      INTEGER NOT NULL DEFAULT 3,
    candidates      TEXT    NOT NULL DEFAULT '[]', -- JSON [{target,confidence,reason}], capped at 64
    fallback_reason TEXT    NOT NULL DEFAULT '',
    callee_usr      TEXT    NOT NULL DEFAULT '',  -- USR of an out-of-roots template instantiation callee (instance bridge)
    callee_expr     TEXT    NOT NULL DEFAULT '',  -- callee expression name of an indirect call (variable / field)
    callee_param    INTEGER NOT NULL DEFAULT -1,  -- formal parameter index when the callee expression is a parameter, else -1
    callee_external INTEGER NOT NULL DEFAULT 0,   -- callee declared outside the project roots (fixed at collect time)
    -- indirect participates in the identity: a direct inner call and the
    -- outer indirect call through its result share one source position.
    UNIQUE(caller_id, file_id, line, col, callee_key, is_virtual, indirect)
);
CREATE INDEX call_sites_caller ON call_sites(caller_id);
CREATE INDEX call_sites_callee ON call_sites(callee_id);
CREATE INDEX call_sites_method ON call_sites(method_id);
CREATE INDEX call_sites_file   ON call_sites(file_id);
CREATE INDEX call_sites_open   ON call_sites(resolved) WHERE resolved = 0;

-- call_sites.callee_external is a fact fixed at collect time from the
-- location of the callee declaration: 1 when the declaring file lies outside
-- the project roots, 0 when inside; indirect calls, operator calls and
-- constructor calls are always 0. A platform callback API is recognized by
-- "the callee name is in the platform list AND callee_external is 1", never
-- by a specific header name. A function whose name is in the list but which
-- is declared inside the project (a same-name function written by the
-- project) is not a platform API: its call site resolves to the in-library
-- symbol as usual, its callback edges come from behavior induction and carry
-- no platform bit.
--
-- At propagation load time a call site's callee name resolves in two tiers:
-- a full match on name, parent, namespace and signature (confidence 1.0), or
-- the same name and parent with a namespace-tail match (confidence 0.7).
-- When neither tier matches the callee is unresolved, and a library symbol
-- that merely happens to be the only one with that bare name is not taken:
-- the call site keeps no callee, links no callee symbol, enters no behavior
-- induction and has no virtual-dispatch edge.
--
-- A call site whose callee name is in the platform list but is declared
-- inside the project accepts the exact tier only (by key, or a full match on
-- name, parent, namespace and signature). The second tier ignores the
-- signature: a listed API that the project only forward-declares and that is
-- defined nowhere in the library is absent from the symbol table, so neither
-- the key lookup nor the exact tier finds it, and the second tier would take
-- it for a same-name function with another signature in the same namespace,
-- producing a wrong callback edge and a wrong handoff fact. Such a call site
-- therefore stays unresolved when the exact tier misses: no callback edge and
-- no handoff fact. A listed name defined in the library is handled as an
-- in-project function.
--
-- When a header site lies outside the rewrite set, reparsing a translation
-- unit that includes it emits the same site again: on the unique-key
-- collision callee_external is updated to the value collected this time,
-- while the other collect-time columns keep their first-written values (a
-- changed include path in the compile command can move the declaration a
-- call site sees). The resolution write-back of propagation and dispatch
-- never touches this column. When several translation units collect
-- different values for the same site, the later write replaces the earlier
-- one: the stored value is the one given by the last translation unit in the
-- batch to emit the site.

-- virtual_dispatch edges (type_id = 7): one row per (caller, concrete
-- target, site). Multiple reachable inferred targets produce multiple rows
-- at the same site — never a single guessed winner. attrs carries
-- dispatch_member|dispatch_virtual|dispatch_inferred (0x0B); family-level
-- fallbacks add dispatch_fallback (0x10) and confidence 0.0.
--
-- Unresolved virtual sites emit exactly ONE family-level fallback marker
-- (dst = the statically resolved callee), not one row per candidate; the
-- full (capped, at most 64) candidate set lives in call_sites.candidates
-- and truncation is spelled out in call_sites.fallback_reason
-- ("...;candidates_truncated"). This keeps a 3,000-member override family
-- to one edge instead of thousands.
--
-- fallback_reason vocabulary: no_dynamic_type_evidence (static-declaration
-- subtree narrowing appends ";static_narrowed"; a subtree over 256 nodes or
-- 16 levels falls back to the full family with ";subtree_overflow"),
-- family_ambiguous, indirect_call, not_virtual, qualified_call,
-- no_callee_symbol; ";candidates_truncated" and ";slot_type_truncated" (the
-- receiver slot's type set was cut by the 32-type propagation cap; consumer
-- note: on low-band multi-candidate (0.4) sites the surviving type set is
-- noise-heavy — may fan-out / family write-back unions can flood a slot
-- with near-whole-library types, so pair the marker with receiver-scope or
-- static-reachability filtering) append
-- as suffixes when applicable. Candidate reasons add static_unique_override
-- (every static receiver type is final-or-concrete and the family has
-- exactly one non-pure implementation: High 1.0, resolved=1), the
-- ";receiver_scope_narrowed" suffix (COM root lifecycle methods
-- AddRef/Release/QueryInterface under the full-family disclosure form:
-- candidates narrowed to the receiver static type's extends descendant
-- closure; members outside it are runtime-impossible targets for the site,
-- and an all-filtered set falls back to the full disclosure), and the
-- "_nearest_converged" suffix (all dynamic types resolved and their nearest
-- overrides converge to one implementation: lifted to Medium 0.7).
--
-- callback_reg edges (type_id = 8): one row per (caller function,
-- callback target, site), confidence 0.7. attrs bits 0-3 carry source
-- bits (0x01 platform API list, 0x02 behavior: parameter called in the
-- function body, 0x04 behavior: parameter stored, 0x08 behavior:
-- parameter forwarded); multiple sources on one row are ORed. The source
-- function (registrar or handoff site) is not a caller in the calls
-- sense: these edges never enter callers/callees/impact/trace/changes;
-- context renders them as their own callback_reg group (platform sources:
-- text labels "registered by" / "registers"; behavior-only sources:
-- "handed off by" / "hands off"; JSON callbackRegistration: true plus
-- callbackSources and callbackEvidence when stored/forwarded entries
-- contribute), and the callers zero-caller hint names the
-- registrars/handoff sites.
--
-- indirect_calls edges (type_id = 9): one row per (caller function,
-- resolved target, site). attrs bits 0x30 carry the resolution tier:
-- indirect_exact (0x10, unique target, confidence 0.8) or
-- indirect_candidate (0x20, one of a bounded multi-target set, confidence
-- 0.7). The tier is judged by these attribute bits, never by the numeric
-- confidence. Read-side semantics: exact edges are first-class inferred
-- call relations in the default precise mode across callers, callees,
-- context, impact, trace and changes (including multi-hop walks); candidate
-- edges are hidden by default and disclosed only with --dispatch-fallback
-- as downgraded entries (indirectTier = "candidate", dispatchStatus =
-- "none") that never enter impact/changes impacted/direct/transitive/
-- fan_in/risk_score. --no-dispatch consumes neither virtual_dispatch nor
-- indirect_calls edges.
--
-- Unresolved indirect calls emit neither a dispatch nor an indirect_calls
-- edge; their call_sites row has indirect=1 and
-- fallback_reason='indirect_call'. Resolved indirect calls have no virtual
-- family, so they emit no virtual_dispatch edge.
--
-- Read-side semantics (query commands, default precise mode): a
-- virtual_dispatch edge with confidence >= 0.7 (1.0 / 0.7) is evidence; at
-- that (caller, site_file, site_line) the proven target replaces the
-- statically resolved family over-approximation (guarded by the calls
-- edge's virtual bit and the target's implementation set). confidence =
-- 0.4 is a weak inference below the default evidence threshold: it names
-- no dynamic target and does not replace the family approximation.
-- confidence = 0.0 is a family marker, never evidence: it suppresses
-- nothing, adds no fan-in, never participates in path finding, and is shown
-- only with --dispatch-fallback. User-visible states are dispatchStatus =
-- "inferred" | "family_estimate" | "none", with dispatchSource =
-- "virtual_dispatch" | "indirect_calls" when a source applies and
-- indirectTier = "exact" | "candidate" for indirect edges or candidate
-- chains. Inferred entries and indirect-tier entries carry
-- dispatchConfidence; family estimates expose no numeric confidence;
-- candidate disclosures keep dispatchStatus "none" and are not counted in
-- risk. The dispatch summary JSON adds indirectExact / indirectCandidate
-- when nonzero. --no-dispatch is the byte-identical static view (no
-- virtual_dispatch or indirect_calls rows consumed).

-- ------------------------------------------------------- analysis_slots ----
-- schema v12: L2 fixed-point terminal state per propagation slot
-- (owner_key_id, var_id) — the warm-start base for incremental analysis
-- (A/D plan). Written by the analysis commit segment (value-diffed when the
-- run went incremental, full rewrite when it degraded to the full path);
-- ver is a code-side constant (analysis_slots_ver): any row with a stale
-- ver makes the next run discard the whole table and recompute from
-- scratch. The owner is the str id of the symbol unique_key (v21): symbol
-- row ids churn when a dirty file's symbols are purged and re-created,
-- the key id does not; the var name is its str id the same way.
-- alias_owner_id/alias_var_id and ret_owner_id/ret_var_id persist the
-- L1/L2c propagation source slots the last run resolved (all four 0 =
-- none) — the witness that lets the next run detect a vanished or
-- re-targeted source edge (deletion propagation follows the OLD edge by
-- design). Rows for slots whose hint rows vanished are deleted by the
-- reconcile pass on every analysis commit.
-- Warm-start fast path beside this table: the slot snapshot file
-- `<db_path>.snap`, a compact full dump of the propagation slot state that
-- every successful analysis commit writes (temp file + atomic replace,
-- after the transaction commits). The next run uses it when the seeded
-- xxh3 of the whole file equals the meta key analysis_snapshot_hash (the
-- seed derives from the program identity string: app version, snapshot
-- format version, analysis_slots_ver, schema version, layout digest) and
-- analysis_snap_bytes equals the file size; otherwise it is discarded and
-- this table is read instead. The table stays the source of truth: the
-- snapshot is an accelerator only — delete it and the result is unchanged.
-- type_set (v20): the type set as a BLOB of 32-bit signed little-endian
-- type ids — ascending, deduplicated; the empty set is the zero-length
-- blob. A type id is the str id of the type key text, so one type set has
-- exactly one byte layout and "did it change" is a byte comparison. The
-- JSON text form callers see is rebuilt on read (keys sorted by text).
CREATE TABLE analysis_slots (
    owner_key_id   INTEGER NOT NULL,   -- str id of the symbol unique_key
    var_id         INTEGER NOT NULL,   -- str id of the var name
    type_set       BLOB    NOT NULL,   -- int32 LE type ids, ascending, deduplicated
    confidence     INTEGER NOT NULL,   -- terminal slot confidence (0..3)
    source         INTEGER NOT NULL,   -- HintSource of the terminal label
    reason         TEXT    NOT NULL DEFAULT '',
    truncated      INTEGER NOT NULL DEFAULT 0,  -- slot-level k_max_types taint
    ver            INTEGER NOT NULL,
    alias_owner_id INTEGER NOT NULL DEFAULT 0, -- last-resolved L1 source slot
    alias_var_id   INTEGER NOT NULL DEFAULT 0,
    ret_owner_id   INTEGER NOT NULL DEFAULT 0, -- last-resolved L2c source slot
    ret_var_id     INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (owner_key_id, var_id)
) WITHOUT ROWID;

-- --------------------------------------------------- passthrough_wrappers --
-- schema v13 (R1 slot infra): registry of passthrough wrapper templates —
-- a class template C<T...> owning a zero-parameter member function whose
-- return type references an own template parameter (atomic<T>::load /
-- optional<T>::value / shared_ptr<T>::get / any custom wrapper: zero-name
-- structural judgement, canonical type-parameter- marker). Pure registry:
-- the unwrap consumer (getter call sites folding the parameter record into
-- the receiver slot) is wave-3; this table itself has zero readers.
-- Keys are weak TEXT references (call_sites.callee_key form); file_id
-- carries the per-file rewrite semantics via the purge cascade.
CREATE TABLE passthrough_wrappers (
    wrapper_key TEXT    NOT NULL,  -- primary template record unique_key
    getter_key  TEXT    NOT NULL,  -- passthrough getter function-form key
    getter_name TEXT    NOT NULL,
    file_id     INTEGER NOT NULL REFERENCES files(file_id) ON DELETE CASCADE,
    line        INTEGER NOT NULL,
    arg_index   INTEGER NOT NULL,  -- own template parameter index returned
    PRIMARY KEY (wrapper_key, getter_key)
) WITHOUT ROWID;

-- ------------------------------------------------------------- includes ----
-- File→file #include graph, CSG-proven separate table (files are not symbols;
-- DEFINES needs no table at all — it IS symbols.file_id). Target is stored as
-- interned RAW text as written ('foo/bar.hpp' or 'vector'); angled-ness is a
-- column, because INCLUSION_DIRECTIVE.included_file is unreliable on some
-- libclang builds (reference D.11: token-scan the directive instead).
CREATE TABLE includes (
    file_id   INTEGER NOT NULL REFERENCES files(file_id) ON DELETE CASCADE, -- includer
    target_id INTEGER NOT NULL REFERENCES str(id),   -- interned target text
    line      INTEGER NOT NULL,
    angled    INTEGER NOT NULL,     -- 1: #include <...>   0: #include "..."
    UNIQUE (file_id, target_id, line)
);
CREATE INDEX includes_target ON includes(target_id);  -- reverse: who includes X

-- -------------------------------------------------------------- imports ----
-- File→module named-import graph (schema v5, the module twin of includes):
-- one row per `import <name>;` / `export import <name>;` directive authored
-- in a module TU's MAIN file. Extracted from CXCursor_ModuleImportDecl with
-- a main-file filter, so a row exists exactly when the build fed the BMI and
-- the import resolved (tier-2); module_name is the cursor spelling verbatim
-- ("std", "cg.util", "cg.util.json"; a foreign corpus's partition imports
-- keep their "mod:part" spelling, stored verbatim).
CREATE TABLE imports (
    file_id   INTEGER NOT NULL REFERENCES files(file_id) ON DELETE CASCADE, -- importer
    module_id INTEGER NOT NULL REFERENCES str(id),   -- interned module name
    line      INTEGER NOT NULL,
    UNIQUE (file_id, module_id, line)
);
CREATE INDEX imports_module ON imports(module_id);   -- reverse: who imports M

-- ----------------------------------------------------- realtime coord ----
-- `ccg update` coordination (schema v6, REALTIME.md): the DATABASE is
-- the coordinator — no lock files, no PID heuristics. pending_updates is
-- the change queue (one row per normalized path; the TEXT PRIMARY KEY
-- deduplicates concurrent enqueues of the same file). update_claim is the
-- singleton exclusive claim: lease_until is unix epoch MILLISECONDS read
-- from the machine's own wall clock (std::chrono::system_clock; the skew
-- consequences are spelled out in REALTIME.md "Clock source and
-- skew"); a
-- claim whose lease has expired is stealable by the next updater, which is
-- the whole crash self-heal. Every coordination step is one SHORT
-- transaction (enqueue plain, claim/take BEGIN IMMEDIATE + busy_timeout);
-- the engine work between them runs with no coordination transaction open.
CREATE TABLE pending_updates (
    path TEXT PRIMARY KEY
) WITHOUT ROWID;
CREATE TABLE update_claim (
    id          INTEGER PRIMARY KEY CHECK (id = 1),  -- singleton row
    holder      TEXT NOT NULL,     -- diagnostic identity (pid + tick)
    lease_until INTEGER NOT NULL   -- unix epoch ms; expired = stealable
);

-- ------------------------------------------------------ contributions ----
-- Compile-entry mapping (v20). An "entry" is one compile command of one
-- translation unit; its identity is the (main file, command digest) pair,
-- the same key fingerprints/failures use. The digest text (64 hex chars)
-- is stored once here. A row is created the first time the entry casts a
-- vote; the same pair reuses that row. Rows go away only through the
-- cascade from files; they are not reclaimed otherwise.
CREATE TABLE contrib_entries (
    entry_id   INTEGER PRIMARY KEY,
    file_id    INTEGER NOT NULL REFERENCES files(file_id) ON DELETE CASCADE,
    cmd_digest TEXT    NOT NULL,
    UNIQUE (file_id, cmd_digest)
);

-- Symbol contributions (schema v18, row lifecycle by vote accounting):
-- one row per (symbol, compile entry) vote. A symbol whose vote count
-- reaches zero is deleted before dispatch loading (the FK cascade takes
-- its edges, hints and call sites). entry_id points at the mapping table
-- above (since v20 the digest is no longer copied into every vote). The
-- PRIMARY KEY starts with sym_id and serves the "does this symbol still
-- have a vote" prefix probe of the zero-vote arbitration; the secondary
-- index (entry_id, sym_id) serves the reverse read "which symbols did
-- this entry vote for" (the input of diff-based retraction). Votes are
-- inserted in ascending symbol id so both trees fill in order.
CREATE TABLE symbol_contributions (
    sym_id   INTEGER NOT NULL REFERENCES symbols(sym_id) ON DELETE CASCADE,
    entry_id INTEGER NOT NULL REFERENCES contrib_entries(entry_id)
        ON DELETE CASCADE,
    PRIMARY KEY (sym_id, entry_id)
) WITHOUT ROWID;
CREATE INDEX symbol_contributions_entry ON symbol_contributions(
    entry_id, sym_id);

-- ---------------------------------------------------- unresolved calls ----
-- Side table (schema v22): call sites whose target cannot be resolved to an
-- exact symbol. Stores caller symbol, site location, source callee expression
-- text, one of four reasons (dependent_uninstantiated, generic_lambda,
-- target_not_indexed, macro_or_unrecognized), and whether the site originated
-- from a dependent call inside a template body (is_dependent). Does not link to
-- a target symbol and does not vote in symbol_contributions. Purged and
-- rewritten per site_file_id with the rewrite set; a file outside the rewrite
-- set whose observers are all in the batch is purged and rewritten the same
-- way (a changed compile command changes what the same header yields, and
-- this table carries no occurrence count), while a file with observers
-- outside the batch keeps its rows. Synchronized with the
-- template side tables: sites with instantiation evidence are omitted,
-- incremental transitions between evidenced and unevidenced delete or restore
-- the row, and for is_dependent = 1 rows the reason is target_not_indexed when
-- the primary template has at least one walked (truncated = 0) row in
-- template_seen_instances and dependent_uninstantiated otherwise, refreshed on
-- incremental transitions.
CREATE TABLE unresolved_calls (
    src_id       INTEGER NOT NULL REFERENCES symbols(sym_id) ON DELETE CASCADE,
    site_file_id INTEGER NOT NULL REFERENCES files(file_id) ON DELETE CASCADE,
    site_line    INTEGER NOT NULL,
    site_col     INTEGER NOT NULL,
    callee_text  TEXT    NOT NULL,
    reason       TEXT    NOT NULL,
    is_dependent INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (src_id, site_file_id, site_line, site_col, callee_text)
) WITHOUT ROWID;
CREATE INDEX unresolved_calls_file ON unresolved_calls(site_file_id);

-- ------------------------------------------- template instantiation evidence --
-- Three side tables for template instantiations (schema v22): dependent
-- calls inside a template body are resolved per instantiation. All three are
-- owned by contribution entries (entry_id FK cascade): the commit stage
-- replaces them entry by entry (old rows of the entry are deleted before the
-- new ones are inserted), and they vanish with entry retirement or file erasure.
-- template_call_evidence: for every instantiation body an entry walked, the
-- exact target resolved at each dependent call site of the primary template;
-- is_virtual separates static calls from virtual calls handed to dispatch
-- analysis; static_receiver_key records the instantiation's true static
-- receiver record key on virtual calls; callee_text / unresolved_reason keep
-- the site's source text so the unresolved_calls row can be restored when the
-- evidence is gone. The edge stage reads it: static targets become exact call
-- edges and vote, while virtual targets synchronize per-callee virtual call
-- site rows and their static receiver sets.
CREATE TABLE template_call_evidence (
    entry_id            INTEGER NOT NULL REFERENCES contrib_entries(entry_id)
        ON DELETE CASCADE,
    src_id              INTEGER NOT NULL REFERENCES symbols(sym_id) ON DELETE CASCADE,
    site_file_id        INTEGER NOT NULL REFERENCES files(file_id) ON DELETE CASCADE,
    site_line           INTEGER NOT NULL,
    site_col            INTEGER NOT NULL,
    dst_id              INTEGER NOT NULL REFERENCES symbols(sym_id) ON DELETE CASCADE,
    inst_display        TEXT    NOT NULL DEFAULT '',   -- instantiation display, unique per instantiation
    inst_usr            TEXT    NOT NULL DEFAULT '',   -- instantiation USR
    callee_text         TEXT    NOT NULL DEFAULT '',
    unresolved_reason   TEXT    NOT NULL DEFAULT '',
    is_virtual          INTEGER NOT NULL DEFAULT 0,
    static_receiver_key TEXT    NOT NULL DEFAULT '',   -- static receiver record key for virtual calls
    PRIMARY KEY (entry_id, src_id, site_file_id, site_line, site_col, dst_id, inst_usr)
) WITHOUT ROWID;
CREATE INDEX template_call_evidence_site ON template_call_evidence(
    src_id, site_file_id, site_line, site_col);
CREATE INDEX template_call_evidence_dst ON template_call_evidence(dst_id);
CREATE INDEX template_call_evidence_file ON template_call_evidence(
    site_file_id);
-- template_seen_instances: the instantiations an entry saw. truncated marks
-- instantiations whose body was not walked because the per-TU walk budget ran
-- out (read by the first-line query note and single-instantiation filtering; a
-- truncated instantiation yields no evidence and leaves no virtual call site
-- in the analysis stage either).
CREATE TABLE template_seen_instances (
    entry_id     INTEGER NOT NULL REFERENCES contrib_entries(entry_id)
        ON DELETE CASCADE,
    src_id       INTEGER NOT NULL REFERENCES symbols(sym_id) ON DELETE CASCADE,
    inst_display TEXT    NOT NULL,
    inst_usr     TEXT    NOT NULL,
    truncated    INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (entry_id, src_id, inst_usr)
) WITHOUT ROWID;
CREATE INDEX template_seen_instances_src ON template_seen_instances(src_id);
-- template_inst_calls: call sites where a caller uses a project template
-- instantiation. Read by the callers instantiation annotation and by
-- per-instantiation filtering; the dispatch commit stage reads the whole
-- table to build its per-call-site instantiation map.
CREATE TABLE template_inst_calls (
    entry_id     INTEGER NOT NULL REFERENCES contrib_entries(entry_id)
        ON DELETE CASCADE,
    caller_id    INTEGER NOT NULL REFERENCES symbols(sym_id) ON DELETE CASCADE,
    callee_id    INTEGER NOT NULL REFERENCES symbols(sym_id) ON DELETE CASCADE,
    site_file_id INTEGER NOT NULL REFERENCES files(file_id) ON DELETE CASCADE,
    site_line    INTEGER NOT NULL,
    site_col     INTEGER NOT NULL,
    inst_display TEXT    NOT NULL,
    inst_usr     TEXT    NOT NULL,
    PRIMARY KEY (entry_id, caller_id, callee_id, site_file_id, site_line, site_col, inst_usr)
) WITHOUT ROWID;
CREATE INDEX template_inst_calls_callee ON template_inst_calls(callee_id);

-- ------------------------------------------ callback parameter evidence ----
-- Callback parameter behavior evidence (schema v22): raw per-site rows saying
-- that parameter N of function F was stored or forwarded. entry_id carries
-- entry ownership and replacement identity (main file plus command digest via
-- contrib_entries); when the same header function is seen by several readers,
-- each entry records its own rows, and re-reading or retiring an entry replaces
-- or removes only that entry's rows. owner_id points at the function symbol
-- (symbol death cascades); inst_usr is the producing function instantiation
-- USR (the same source as template_inst_calls.inst_usr), and the empty string
-- marks a non-template function or template pattern body (the parent node
-- shared by every instantiation of the function); file_id is the evidence
-- site's file (usually the header defining the function), cleared by file on
-- header rewrite. mode is a closed enum: 1 means the parameter is stored
-- (written to a field, constructor initializer list, container, global slot,
-- struct member, aggregate or lambda capture), 2 means it is forwarded (passed
-- as a call argument). When the forwarding target resolves, related_key is the
-- target function unique key, related_param is the target formal parameter
-- index (0-based), and related_inst_usr is the target template instantiation
-- USR when the target is a template instantiation; for a plain function or an
-- explicit specialization, related_key and related_param are kept and
-- related_inst_usr is the empty string; for an out-of-roots or unresolved
-- target, related_key is the empty string, related_param is -1 and
-- related_inst_usr is the empty string.
CREATE TABLE callback_param_evidence (
    entry_id          INTEGER NOT NULL REFERENCES contrib_entries(entry_id)
        ON DELETE CASCADE,
    owner_id          INTEGER NOT NULL REFERENCES symbols(sym_id) ON DELETE CASCADE,
    inst_usr          TEXT    NOT NULL DEFAULT '',
    param_index       INTEGER NOT NULL,
    mode              INTEGER NOT NULL,
    file_id           INTEGER NOT NULL REFERENCES files(file_id) ON DELETE CASCADE,
    line              INTEGER NOT NULL,
    col               INTEGER NOT NULL,
    related_key       TEXT    NOT NULL DEFAULT '',
    related_param     INTEGER NOT NULL DEFAULT -1,
    related_inst_usr  TEXT    NOT NULL DEFAULT '',
    PRIMARY KEY (entry_id, owner_id, inst_usr, param_index, mode, file_id,
                 line, col, related_key, related_param, related_inst_usr)
) WITHOUT ROWID;

-- ------------------------------------------- callback handoff sites ----
-- Callback handoff facts (schema v22, site granularity and subject
-- granularity): a row reads "caller src_id, at the call site (site_file_id,
-- site_line, site_col), handed target dst_id to parameter param_index of
-- callee_id, justified by the source_bits of subject inst_usr". inst_usr is
-- the same fact subject as in callback_param_evidence: the empty string is the
-- callee's generic subject (a non-template function or a template pattern
-- body), a non-empty value is one instantiation; source_bits are the source
-- bits actually in effect for that subject at that call site (OR of 0x02
-- called, 0x04 stored, 0x08 forwarded). The first four primary key columns
-- (src_id, dst_id, site_file_id, site_line) are the natural key of a
-- callback_reg edge: edge identity stops at the line, facts finer than a line
-- live here, and a behavior-sourced callback_reg edge is this table grouped
-- by those four columns with the source bits ORed — the line-granularity
-- projection. Both are cleared and rewritten in the same dispatch commit;
-- when a site file is rewritten, purge_file clears this table's rows of that
-- site file together with that file's callback_reg edges, so they live and
-- die together. src, dst and callee reference symbols with cascade,
-- the site file references files with cascade, exactly like the edges table;
-- no auto-increment edge id is referenced. Platform-list edges write no fact
-- rows (their facts already are the callee name, the outside-roots flag and
-- the argument targets in call_sites).
CREATE TABLE callback_handoff_sites (
    src_id        INTEGER NOT NULL REFERENCES symbols(sym_id) ON DELETE CASCADE,
    dst_id        INTEGER NOT NULL REFERENCES symbols(sym_id) ON DELETE CASCADE,
    site_file_id  INTEGER NOT NULL REFERENCES files(file_id) ON DELETE CASCADE,
    site_line     INTEGER NOT NULL,
    site_col      INTEGER NOT NULL,
    callee_id     INTEGER NOT NULL REFERENCES symbols(sym_id) ON DELETE CASCADE,
    param_index   INTEGER NOT NULL,
    inst_usr      TEXT    NOT NULL DEFAULT '',
    source_bits   INTEGER NOT NULL,
    PRIMARY KEY (src_id, dst_id, site_file_id, site_line, site_col,
                 callee_id, param_index, inst_usr)
) WITHOUT ROWID;
```

## 3. Bitfield dictionaries (documented contract, not tables)

`symbols.flags`:

| bit | meaning |
|---|---|
| 0x01 | is_struct (kind record) |
| 0x02 | is_union (kind record) |
| 0x04 | is_template (primary template) |
| 0x08 | is_partial_specialization |
| 0x10 | is_virtual (methods) |
| 0x20 | is_pure_virtual |
| 0x40 | is_static (methods/variables) |
| 0x80 | is_constexpr |
| 0x100 | is_const (methods — also the `\|c` unique_key suffix) |
| 0x200 | external_body (symbol body lives outside the indexed roots) |
| 0x400 | is_final (records — C++ final, evidence is the CXXFinalAttr child cursor) |
| 0x800 | from_cxx (the stored display spelling of this row comes from a C++ TU; an incremental batch with C emitters only does not overwrite `param_types` or this bit) |

`edges.attrs` for `extends`: bits 0-1 access (0 public, 1 protected, 2
private), bit 2 is_virtual. For `calls`: bits 0-2 dispatch (0 direct, 1
member, 2 virtual-dispatch suspected), bit 3 (`0x08`) marks direct
non-dependent call provenance, and bit 4 (`0x10`) marks template
instantiation evidence provenance; when a direct call and a dependent call on
the same line target the same symbol both bits are preserved via bitwise OR
so targeted incremental pruning and single-instantiation query filtering
never drop direct call edges. For `specializes` (if the probe lands): bits 0-3 hold the
template argument count. For `uses`: bits 0-2 hold the declaration-site
flavor that produced the edge (0 field, 1 param, 2 return, 3 local,
4 variable); when a parameter and the return type reference the same record
on one line the site folds (occurrences counts the repeats) and attrs keeps
the first flavor in walk order (return, then params, then locals). For
`indirect_calls`: bits 4-5 (`0x10` / `0x20`, mask `0x30`) hold the
resolution tier — `0x10` unique target (confidence 0.8), `0x20` one of a
bounded multi-target set (confidence 0.7); queries judge the tier by these
bits, never by the numeric confidence. For `virtual_dispatch`: bits 0-2
carry dispatch kind, bit 3 (`0x08`) inferred evidence, bit 4 (`0x10`)
family-level fallback. For `callback_reg`: bits 0-3 (mask `0x0F`) hold
source bits — `0x01` platform system API list (the callee name is in the
list and the callee is declared outside the project roots, i.e.
`call_sites.callee_external` is 1; a same-name function declared inside the
project is not a platform API: its call site resolves to the in-library
symbol as usual and its callback edges come from behavior induction),
`0x02` behavior: parameter
called in the function body, `0x04` behavior: parameter stored, `0x08`
behavior: parameter forwarded; multiple sources on the same row are ORed.
The dispatch commit stage merges the called facts in
`call_sites.callee_param` with the stored and forwarded evidence in
`callback_param_evidence` by fact subject (function symbol, instantiation
USR): the empty instantiation is a non-template function or template pattern
body and serves as the parent node of every instantiation of the function.
There is exactly one enumeration rule for fact subjects: the generic subject
is one node and every instantiation USR is another node; the nodes of a call
site are the generic subject plus every instantiation it actually calls
according to `template_inst_calls`, and the nodes of a fact subject are the
generic subject plus itself. Reading a subject's effective source bits per
formal parameter position ORs the bits of its nodes, so an instantiation's
bits are the generic bits OR its own bits. It
computes a reverse closure over forwarding relations by target subject
(target function symbol, related_inst_usr): when the target formal parameter
is a callback parameter under this read rule, the forwarding source
node gains the forwarded source bit (an empty-instantiation source writes to
the parent node, a non-empty source only to that instantiation node). For
edge emission each call site takes its nodes, resolves the argument target
per formal parameter position (direct target key, argument slot anchor, or
return slot), and writes one `callback_handoff_sites` fact row for every
(node, parameter position, target) whose bits are non-zero; the
behavior-sourced edge is exactly those facts grouped by (source, target,
file, line) with the source bits ORed. The fact table is cleared before the
facts are written and the callback edges are cleared before they are written,
all in the same pass, so edges and facts cannot disagree. An explicit
callable parameter forwarded to an unresolved target
counts as a callback parameter; a template-dependent parameter forwarded to
an unresolved target produces no evidence. Platform-list edges record only
the edge — their facts already are the callee name, the outside-roots flag
and the argument targets in
`call_sites`, which the natural key maps back to. Edge type 8 is cleared as a
whole
and re-emitted on every dispatch commit, so its `occurrences` stays 1 and
never grows across re-indexing.

Evidence contributing entries for a callback edge are not stored on the
edge: at query time the edge's natural key (source, target, site file, site
line) reads `callback_handoff_sites`, joined with `callback_param_evidence`
on `owner_id = callee_id`, `param_index` and `inst_usr` (fact subject to fact
subject), and `entry_id` is joined to `contrib_entries` for the entry main
file and command digest. After fetching, only evidence rows whose mode's
source bit (`callback_source_bit_of_mode`) is contained in the ORed source
bits of that subject's fact rows are kept — generic evidence is brought out
only by generic fact rows and instance evidence only by fact rows of the same
instance — filtered by the bits actually in effect for this call site and
this subject rather than by the whole edge's attributes. Evidence for the
called bit still stays out of provenance (its facts are
`call_sites.callee_param`). Viewing a
single main file or entry is done by filtering on those two fields in the
query layer; storage keeps the union of all live entries instead of silently
picking one.

Merge rule for attribute bits when the same site row is observed more than
once (`cg::db::merge_edge_attrs`): callback registration edges OR the source
bits (`0x01`-`0x08`, mask `0x0F`) into the stored value; call edges OR the
direct-call provenance bit (`0x08`) and the template-evidence provenance
bit (`0x10`) into the stored value, while every other bit of a call edge
and every other edge type stays first-writer-wins. The in-batch site
ledger, the edge-row conflict update and the targeted edge insert all apply
the same rule, so building with waves off and with waves on yields the same
row.

`callback_param_evidence.mode` is a closed enum: `1` means the parameter is
stored and `2` means it is forwarded. When the forwarding target resolves,
`related_key` and `related_param` hold the target function unique key and
target formal parameter index (0-based), and `related_inst_usr` additionally
holds the target template instantiation USR when the target is a template
instantiation; for a plain function or an explicit specialization,
`related_inst_usr` is the empty string; for an out-of-roots or unresolved
target, `related_key` is the empty string, `related_param` is `-1` and
`related_inst_usr` is the empty string.
Observations of the same site with different instantiations or targets each
keep their own row; the primary key includes the source instantiation and the
forwarding target triple, so sites are neither withdrawn nor conflicting
targets dropped. The table is kept separate from the "parameter called" fact
in `call_sites.callee_param`: the latter stays in the call-site table without
an instantiation column (recorded under the generic empty-instantiation
subject), and any unified callback-parameter query reads both rather than
copying called sites into this table.

Virtual call sites produced from template instantiations in `call_sites`:
when one template call site is instantiated with several argument types into
different virtual methods, each target virtual method gets its own row keyed
by `(caller_id, file_id, line, col, callee_key)` (each row keeps its own
`callee_id`, `callee_name`, `callee_ns`, `callee_parent`, `callee_sig`,
`callee_const`, `method_id` and `method_key`, independent of the order in
which instantiations were stored). Only instantiations that resolve to the
same target virtual method merge their static receiver types into that row's
`receiver_static` set; when instances are added, shrink, or vanish, each
target virtual method's row has its static receiver set recomputed or is
deleted independently.

## 4. Versioning and migration

Current version: **22**. `meta.schema_version` is checked on every open.

- **No cross-version migration is maintained while the project is
  unreleased.** A fresh db is created at the current version in one step;
  an existing db whose `schema_version` does not match — older, newer, or
  missing — is refused with a clear error advising `ccg index --force`
  (which recreates the file).
- Bump the version on incompatible DDL change or an extraction change
  that alters stored rows for unchanged sources. Post-release, evaluate
  an auto-migration for purely additive changes; until then the recreate
  path is the only one.

## 5. Write-path shapes (all via sqlpp23, probe-proven)

```sql
-- intern (prepared once):  INSERT INTO str(s) VALUES(?) ON CONFLICT(s)
--                          DO NOTHING RETURNING id;   (+ in-memory cache:
--                          std::unordered_map<std::string, i64>; the map makes
--                          repeat interns free and the RETURNING covers cold ones)
-- symbol upsert:           INSERT INTO symbols(...) VALUES(...)
--                          ON CONFLICT(unique_key_id) DO UPDATE SET
--                          file_id=excluded.file_id, line=excluded.line,
--                          col=excluded.col, flags=excluded.flags, ...
--                          RETURNING sym_id;
-- edge upsert (prepared, split - a single INSERT..DO UPDATE..RETURNING
--                          cannot be prepared on the sqlpp23 pin and its
--                          per-row re-parse dominated the store phase):
--                          INSERT INTO edges(...) VALUES(...)
--                          ON CONFLICT(src_id,dst_id,type_id,site_file_id,site_line)
--                          DO NOTHING;            -- 0 affected rows = conflict
--                          SELECT edge_id FROM edges WHERE <site key>;
--                          UPDATE edges SET occurrences = occurrences + ?
--                          WHERE edge_id = ?;
-- per-file purge (re-index): DELETE FROM edges      WHERE site_file_id = ?;
--                            DELETE FROM includes   WHERE file_id = ?;
--                            DELETE FROM symbols    WHERE file_id = ?
--                              AND unique_key_id NOT IN (<fresh batch ids>);
--                            (FK ON DELETE CASCADE removes the purged symbols'
--                             incoming/outgoing edges automatically)
-- batch classify (avoid per-row SELECTs): SELECT unique_key_id FROM symbols
--                                          WHERE file_id = ?;  -- once per file
-- hint upsert (v21):        INSERT INTO type_hints(..., var_id, type_set,
--                                                  related_key_id, ...)
--                          VALUES(...);   -- var name, related key and every
--                          -- type key are interned into str first; type_set is
--                          -- bound as a BLOB of int32 type ids
--                          ON CONFLICT(owner_id, file_id, line, col, var_id,
--                                      source) DO NOTHING;
-- slot upsert (v21):        INSERT INTO analysis_slots(..., type_set, ...)
--                          VALUES(..., ?, ...);   -- type_set bound as a BLOB
--                          ON CONFLICT(owner_key_id, var_id) DO NOTHING;
--                          UPDATE analysis_slots SET ... WHERE owner_key_id = ?
--                            AND var_id = ?;      -- 0 affected rows = conflict
-- contrib entry (v20):      INSERT INTO contrib_entries(file_id, cmd_digest)
--                          VALUES(?, ?)
--                          ON CONFLICT(file_id, cmd_digest) DO NOTHING;
--                          SELECT entry_id FROM contrib_entries
--                            WHERE file_id = ? AND cmd_digest = ?;
-- vote (v20):               INSERT INTO symbol_contributions(sym_id, entry_id)
--                          VALUES(?, ?)
--                          ON CONFLICT(sym_id, entry_id) DO NOTHING;
```

Prepared statements are created once per `GraphStore` and reused; the whole
import of one TU batch runs inside a single transaction (`BEGIN` … `COMMIT`
via the connection), which is also the biggest performance lever SQLite
offers for bulk loads.

**Batch dedup before the statement storm (v7).** Every TU re-emits every
declaration in its include closure, so the raw write stream carries a large
constant factor of identical rows. Stage A folds the batch by `unique_key`
in memory: insert order = first appearance (so `sym_id`s match a serial
run), column payload = last emission (identical to the prepared upsert's
last refresh). Stage B folds by `(src,dst,type,site_file,site_line)`:
`occurrences` sum, `attrs` OR-ing only the two provenance bits of call
edges and otherwise first-writer-wins, `confidence` first-writer-wins
(identical to the INSERT-DO-NOTHING + `occurrences = occurrences + ?` shape
above). Only the folded rows touch SQLite; measured on the reference corpus this is ~17.6x fewer
symbol statements and ~7.2x fewer edge statements.

**Failure records (v7).** A failed (file, digest) entry writes one
`failures` row (insert-do-nothing + keyed update, mirroring fingerprints);
a succeeding job deletes its row, and digest retirement prunes rows exactly
like `fingerprints`. Those rows drive the pass-1 skip decision in §7.

## 6. Size-economy analysis (100k LOC codebase)

Assumptions (calibrated against the reference corpus shape): ~300 TUs,
~900 distinct files (headers + sources), ~18k definition symbols
(~8k free functions, ~4k methods/ctors/dtors, ~1.5k records, ~2.5k fields,
~1k enums+enumerators, ~1k variables/aliases), ~50k edge sites (~45k calls,
~1.5k extends, ~1.5k overrides, ~2k alias/friend), ~15k include rows.

What is INTERNED (stored once in `str`, referenced by id):

| content | distinct ≈ | avg bytes | why |
|---|---|---|---|
| unqualified names | 12k | 18 | repeated across TUs/namespaces/edges |
| unique_keys | 18k | 45 | referenced by symbols + in-memory dedup |
| namespace paths | 300 | 14 | massively repeated |
| file paths | 900 | 70 | the single biggest win: each path otherwise appears on every symbol/edge/site it owns — 20-60x repetition |
| include targets | 3k | 24 | repeated per includer |

Dictionary ≈ 34k rows × ~40 B payload + index overhead ≈ **2.0 MB**.

What is INLINED (never interned — justified per column):

- `sig_hash`: a 64-bit integer REPLACES the signature text on every
  function-like symbol (~13k × ~45 B of param text → 8 B each; full
  `param_types` JSON kept only where resolution needs it, ~13k × ~30 B).
- `line`/`col`/`flags`/`attrs`/`occurrences`/`confidence`: fixed-size
  integers; interning integers is meaningless.
- `content_hash`: unique per file by construction — interning would only add
  a row per file.
- `meta.value`, `last_error`, the two JSON columns: single-occurrence or
  sparse-by-nature.

Row budgets and totals (per-row figures include SQLite varint header + page
slack; treat them as order-of-magnitude budgets, to be re-measured against
a large reference corpus and recorded here):

| table | rows | ≈ bytes/row | ≈ total |
|---|---|---|---|
| str | 34k | 60 | 2.0 MB |
| symbols | 18k | 75 (+30 JSON on ~13k) | 1.8 MB |
| edges | 50k | 50 | 2.5 MB |
| includes | 15k | 30 | 0.5 MB |
| files | 900 | 110 | 0.1 MB |
| indices (5 symbol + 3 edge + 2 str + 1 include) | — | — | ~2.5 MB |
| **total ccg.db** | | | **~9-10 MB** |

Non-interned counterfactual: file paths inlined on symbols/edges/sites
(~70k references × 70 B = 4.9 MB vs 0.06 MB of ids + 0.06 MB dictionary
entries) and signatures inlined twice (symbol + resolution) would land around
15-17 MB — the interning design saves ~40% of bytes, but the second-order
effect matters more: INTEGER ids make every hot query (name → symbols,
symbol → edges) an indexed-integer join instead of a TEXT scan, and dedup by
construction is what keeps re-indexing from double-storing anything.

Edge economy: one row per SITE (not per observation) bounded by real call
sites in the code; the occurrences counter folds re-observations of the same
site (every TU that includes a header re-sees its calls) into an integer
instead of a row — on header-heavy corpora this is the difference between
50k and 200k+ edge rows.

## 7. Incremental re-index policy (per-file replacement + include closure)

`ccg index` against an existing db defaults to INCREMENTAL; `--full` (or a
fresh db) re-parses everything. Acceptance property: for any sequence of
edits, incremental(db) equals a from-scratch full re-index of the final tree
state on every table (timing/meta columns exempt); the ctest suite pins this
with normalized, storage-order-id-free comparisons on the sample2 fixture.

### Freshness: build-system semantics (fingerprints table)

Per tracked file, with mtime/size from stat and the command digest per
compile-db entry:

1. FAST PATH — stat identity (mtime + size) unchanged AND command digest
   unchanged AND `parse_status = ok` → skip. O(stat), no hashing.
2. STAT CHANGED — confirm with sha256 against `files.content_hash` before
   re-parsing: a checkout or branch switch touches every mtime with
   identical content, and re-parsing the corpus costs minutes while the
   confirm costs seconds. Content same → skip, refresh the stat. In other
   words an mtime-only `touch` never triggers a re-parse; changing the
   file's CONTENT does. The same rule governs a failure-skipped TU's main
   file: its stat moving is re-confirmed by `failures.content_hash`, so a
   touch keeps the failure skip and only a content edit forces a retry.
3. COMMAND DIGEST CHANGED — stale regardless of content: this is the
   structured diff of compile_commands.json (a Release db over a Debug one
   must re-parse even though every hash matches). The digest is taken over
   the canonicalized replay argv, so cmake regenerating the db in arbitrary
   entry order changes nothing. Rows for RETIRED digests (changed command,
   dropped entry) are pruned on every index run, so the table always holds
   exactly the fingerprints a from-scratch full index would write.
4. `--paranoid` — skip the stat shortcut and hash every file; closes the
   mtime-preserving-copy edge. No fingerprint row (crashed run) or non-ok
   status also means stale.
5. Duplicate TUs (identical main file + identical digest) share one parse.
6. CASE DRIFT — an entry whose main file misses the exact stored spelling
   but folds onto it (ASCII case-fold, confirmed the same file via
   `std::filesystem::equivalent`, so genuinely distinct case-differing
   files on POSIX stay distinct) reuses the file row: the stored spelling
   is refreshed and the run re-parses and rewrites every tracked file,
   because unique keys embed the path text — the state a fresh full index
   of the re-spelled compile db produces. Without this a re-spelled db
   duplicated every file row it touched (and, through the new spellings'
   cursor paths, every header subgraph). Folded-duplicate rows left by a
   pre-fix run are healed (merged, lowest id keeps the row) at the start of
   the next run — including `--full`.
7. PREVIOUS FAILURE (v7) — a per-entry `failures` row replaces the old
   "files.parse_status != ok" retry gate. The entry retries when there is
   no row (historical Ok or never attempted), when its engine token, module
   feed generation, extraction roots or recorded dependency closure changed,
   when the main file's stat/hash differs from the recorded failed attempt,
   when a transient class's `retry_after` has elapsed, or when the entry is
   seeded / `--force`. Otherwise it is a FAILURE SKIP: it counts as failed,
   produces no parse job, does not doom the file's symbols, and does not
   seed the include closure. The recorded dependency closure is MERGED,
   never overwritten: a retried failure usually computes an empty closure
   because the failed TU's `includes` rows were cleared on the previous
   failure, so an empty snapshot keeps the prior paths (and a fresh
   snapshot is unioned, same path taking the fresh stat). Retained paths
   are re-encoded from their current stat, so the record advances to the
   world of this retry instead of re-triggering forever; a later fix to a
   retained header still pulls the TU into `reached` and retries it.
   Dependency paths are compared by stat: an mtime-only touch of a retained
   dependency DOES trigger one retry (the new stat is then recorded).
   Content-hash rechecking applies to the MAIN file only: touching a main
   file without changing its bytes never retries it.
   The doom decision is per FILE — a file with
   any live Ok entry (a successful sibling digest this run, or a fresh
   historical-Ok entry) keeps its symbols; only a file whose every live
   entry failed is purged. `files.parse_status` is likewise a whole-file
   aggregate (Ok if any live entry is Ok). This is what stops one broken
   compile-db entry from escalating into a corpus-wide re-parse (reference
   corpus: 11 failed TUs, 3 of them with a successful sibling, previously
   679 TUs / 244 s of no-op work).

### Dirty set and expansion

Direct-dirty = mains the freshness check flags + every tracked file whose
content changed (headers are statted and hash-confirmed the same way) +
files deleted from disk + source files that left the compile db (TU-set
delta: removed from the build, EXCLUDE_FROM_BUILD, a compile db no longer
passed). A directly-dirty main is a REWRITE seed exactly like a
content-dirty header: its own site rows (edges, includes) must purge and
rewrite, or a body edit leaves pre-edit line numbers behind while the
symbol upserts refresh. The set expands over the recorded `includes` table:
any TU whose transitive include closure hits a dirty file is dirty (include
targets resolve by includer-directory join, then conservative path-suffix
match; a target matching several files resolves to all of them). In force
mode every tracked file is a rewrite seed, which is what makes `--full`
equivalent to rebuilding the db in place.

### Replacement, coverage, and occurrence counters

Occurrence counters count OBSERVERS — TUs whose closure contains the site's
file — so a file's site edges are purged and rewritten only when its TU
coverage is COMPLETE: the backward expansion reaches every observer of
everything it seeds, so every file in the rewrite set has all its observers
in the batch (or is brand new). Unreached files keep their rows untouched;
their content and observer set are unchanged, so the stored rows already
equal what a full re-index would write. A second pass pulls in observer-set
changes from include edits, new TUs, and dropped TUs; it does not re-parse
TUs whose edges referenced symbols being purged (sites in otherwise clean
files wait for the translation unit observing them to be reparsed next).
Failed and disk-missing mains seed their forward include closure exactly
like dropped entries: everything they used to observe loses their
occurrence bump, so the remaining observers re-parse
and the counters stop counting the dead TU. The same observer-exit seeding
covers a PARSE-MULTIPLICITY change of a main: occurrence counters count one
bump per (main, command digest) parse, so when a main's live entry count
changes — one of two divergent duplicate entries dropped (every surviving
digest still matches, so without this the run reports skipped-all and the
dropped parse stays a phantom observer forever), a second divergent entry
added, or the last entry gone while another TU still includes the file —
the main's forward closure re-covers and the counters rebuild from the live
entry set only. A pure digest replacement (same entry count) is excluded:
the parse count is unchanged and the main's own re-parse already covers its
sites. The whole wave is read-only, so
`--dry-run` executes it (parsing the dirty set) to report the exact plan.

Deletion semantics: files absent from disk, sources absent from the compile
db, and headers nothing includes anymore are erased by an orphan sweep
(forward reachability from the current TU mains over the includes table) —
a full re-index of the same tree + db would create none of those rows. A TU
that fails to re-parse is recorded failed and its previous rows are purged,
matching a fresh index that would produce none; its files row still records
the content hash of the bytes the parse was attempted against, exactly what
a fresh full run would hash. The resolver retires every pre-run symbol of
rewrite-covered files (phase A revives whatever it re-upserts), so no edge
ever resolves onto a row the same transaction deletes.

Deferred-edge resolution: a call edge links its symbol by exact match
only (name, parent record, namespace, signature hash and `const`
qualification all equal) and never guesses by name. The targets of
`type_alias` and `uses` edges take their identity from the declaration:
when the target's definition is visible the edge carries the target's
exact key directly (a type alias may point at a record, an enum or
another alias), and only a project-internal forward declaration enters
the name-based resolution here with name metadata. That name-based
resolution applies to the deferred edges `overrides`, `type_alias` and
`uses` in two tiers: a full match on name, parent, namespace and
signature (confidence 1.0), or the same name and parent with a
namespace-tail match (confidence 0.7). When neither tier matches the
edge is unresolved, and a library symbol that merely happens to be the
only one with that bare name is not taken. A candidate must have the
kind the target metadata took from the declaration (record or enum for
`type_alias`, always record for `uses`). When a candidate is defined in
a file outside the emitting translation unit, it is skipped if another
file holds another definition with the same identity, and that check
also looks only at candidates of that kind: in the C idiom of a
same-name opaque handle (`typedef struct lua_State lua_State;`) the
alias and the record differ only in kind, so the alias never becomes the
target of its own `type_alias` edge. A repeated declaration whose target
is the alias itself emits no edge and counts no drop. Reducing the
same-name candidates of a bare name from several to one by purging is
not what makes any edge resolve.
When a type alias reaches no declaration (built-in types, function
types, template parameters) or the declaration lies outside the project
roots, no `type_alias` edge is emitted; the extraction stage counts one
drop for a target outside the project, which does not enter
`unresolved edges dropped`; these drops are summed over the translation
units parsed in this run and reported in the index summary line
`edges dropped, target outside project: N`. A member alias or member enum
instantiated from a class template (a member of a class template
instance) emits no edge either — only the member written in the template
is in the library — and counts no drop, since the target lies inside the
project.

Path identity: extracted paths are re-spelled to each segment's on-disk
case and then the run's root prefix is restored (case-drift rule 6 above:
a UNIFORMLY re-spelled tree still converges to the current spelling), so a
compile db whose `-I` spellings disagree in case with its file fields yields
one identity per physical file — unique keys embed the path, and two
spellings would mint a duplicated subgraph that not even `--full` could
heal (both spellings always reappear). Case-SENSITIVE filesystems keep
distinct same-fold files distinct: a directory holding two entries that
differ only in case leaves both spellings verbatim.

Deletion also touches the hash bookkeeping: a previously-indexed main that
goes missing from disk keeps its (failed) row but loses its content hash —
a fresh full run of that tree never hashed the file, and the bytes behind
the old hash no longer exist.

Known boundary (documented): edges from clean files that could NEWLY resolve
against symbols ADDED this run are not retried — a call site whose target
is not recognized stores only its callee expression text and reason in
`unresolved_calls`, with no target metadata to re-resolve against, and
waits for the translation unit observing it to be reparsed next; the
equivalence suite's add-file case therefore adds an independent TU. The
REMOVAL direction is the same boundary: even when a purge leaves deferred
edges in a clean file resolvable again, they too are re-emitted only when
a translation unit observing that file is reparsed next; this run makes
no attempt to redo them.

## 8. Query support shapes

- Tier lookup (CLI.md §matching): `symbols_name`; the qualified/namespace
  filtering itself runs in memory over the resolved rows (the v6
  `symbols_ns` index had no query consumer and was dropped in v7).
  Substring tier = `str.s LIKE '%x%'` joined to symbols (str is small);
  fuzzy tier = candidates from the substring tier scored in-process
  (case/separator-insensitive similarity) — no FTS needed at this scale.
- callers/callees: `edges_dst` for upstream; downstream uses the
  `edges_site` UNIQUE index's leftmost `src_id` prefix (the separate
  `edges_src` index was dropped in v7 — it was never chosen by the
  planner), aggregated `MIN(site_line)`, `SUM(occurrences)` per (src,dst).
- impact BFS: repeated callers/callees queries per frontier; depth-limited;
  visited-set in memory.
- trace: bidirectional BFS over the same neighbor queries.
- include cycles (LATER `check`): recursive CTE over `includes` joined to
  `files`+`str` restricted to project-internal, non-angled targets.
- stats: GROUP BY joins against the seeded kind/type lookup tables.
