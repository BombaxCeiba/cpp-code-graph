# cpp-code-graph v1 — SQLite 模式（ccg.db）

一个文件即一个数据库，由一行 `meta` 记录其版本。下面全部 DDL 在首次打开时
通过 sqlpp23 连接的调用运算符（`db(R"(...)")`）逐字执行；`:memory:` 数据库
（测试）得到完全相同的处理。

## 1. 连接 PRAGMA（每次打开时）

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

`journal_mode`/`synchronous` 在打开时设置一次；`foreign_keys` 与
`busy_timeout` 是逐连接设置，由 `GraphStore` 在每次打开时重新设置
（`busy_timeout` 30 秒 = 模式常量 `default_busy_timeout_ms`；sqlpp23 的
sqlite3 连接器自身没有超时旋钮，所以这条 PRAGMA 是唯一的设置点）。

## 2. 完整 DDL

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
    confidence   REAL NOT NULL DEFAULT 1.0,    -- 静态 calls 边恒为 1.0；
                 -- virtual_dispatch 边为 1.0 / 0.7 / 0.4 / 0.0；
                 -- callback_reg 为 0.7；indirect_calls 为 0.8（精确档）/
                 -- 0.7（候选档）；其余延迟边（如 type_alias）可为 1.0 / 0.7
    occurrences  INTEGER NOT NULL DEFAULT 1,   -- UPSERT ... occurrences =
                 -- occurrences + 1 (excluded) on conflict
);
CREATE UNIQUE INDEX edges_site ON edges(src_id, dst_id, type_id, site_file_id, site_line);
-- edges_src was dropped in schema v7: edges_from already uses the
-- edges_site UNIQUE index's leftmost prefix (src_id), and every edge write
-- pays for one less B-tree. edges_dst stays (callers / upstream).
CREATE INDEX edges_dst ON edges(dst_id, type_id);   -- callers / upstream (impact)
CREATE INDEX edges_own ON edges(site_file_id);      -- per-file purge
-- edges_dispatch（type_id = 7 部分索引）在 schema v19 并入 edges_type：
-- 普通索引已完全覆盖它；部分索引对其余边类型零维护，双份并存时付
-- 双份维护账的只有 virtual_dispatch 一种边。edges_type 服务按类型取行
-- （Extends/Specializes 继承图装载、dispatch 证据整读、整类计数）；
-- 代价是全部边类型的每次插入与删除都多维护一棵 B 树、约每十万行边
-- 多占 1MB 库体积，换取任意边类型的索引直达装载。
CREATE INDEX edges_type ON edges(type_id);         -- 按类型取行（v19）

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

-- call_sites.callee_external 是采集时按被调函数的声明位置写定的事实：声明
-- 文件在项目根之外为 1，之内为 0；间接调用、运算符调用与构造调用的站点恒为
-- 0。平台回调接口的认定是“被调名字在平台名单里，且 callee_external 为 1”，
-- 不按具体头文件名判。名字在名单里但声明在项目内的函数（项目自己写的同名
-- 函数）不算平台接口：调用点解析成库内符号后，回调边由行为归纳而来，不带
-- 平台位。
--
-- 调用点的被调名字在传播装载时按两档解析：名字、父、命名空间、签名全匹配
-- （把握 1.0），或名字、父相同且命名空间尾部匹配（把握 0.7）。两档都不中
-- 就是解析不到，不按裸名认库内唯一同名的函数：调用点的被调留空，不连被调
-- 符号，不进行为归纳，虚派发里也没有它的边。
--
-- 名字在平台名单里而声明在项目内的调用点只认精确一档（按键，或名字、父、
-- 命名空间、签名全匹配）。第二档不看签名：项目内自己前置声明、库里没有定义
-- 的名单接口不在符号表里，按键与精确档都找不到它，若落到第二档会被认成同一
-- 命名空间里另一个签名的同名函数，连出错误的回调边与交付事实。所以这类调
-- 用点精确档不中就是解析不到，不出回调边，不出交付事实；库里有定义的按项目
-- 内函数处理。
--
-- 头文件里的站点不在重写集里时，包含它的翻译单元重新解析会让同一站点再
-- 发射一遍：撞上唯一键后 callee_external 更新成这次采集的值，其余采集期列
-- 保持首次写入的值（编译命令的包含路径一变，同一个调用点看到的声明位置
-- 就可能变）。传播与派发的解析回填不改这一列。同一站点被多个翻译单元各自
-- 采集出不同的值时后写覆盖先写：库里留下本批最后一个发射它的翻译单元给出
-- 的值。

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
-- 旁路表（schema v22）：认不出精确目标的调用点，只记调用者符号、站点坐标、
-- 源码里书写的被调表达式文字、原因四类之一（dependent_uninstantiated /
-- generic_lambda / target_not_indexed / macro_or_unrecognized）以及是否来自
-- 模板依赖调用（is_dependent）。不连目标符号、不进 symbol_contributions
-- 记账。按 site_file_id 随重写集清理重写；不在重写集但观察者全在本批的文件
-- 同样整文件清除并按本次采集重写（编译命令一变，同一份头文件给出的观察就
-- 会变，这张表没有出现计数可沿），观察者不全在本批的文件行保持不动。与
-- 模板实例旁路表联动：有实例证据的站点不写入本表，增量中证据由无变有或
-- 由有变无时同步定点删除或补回对应行；对于 is_dependent = 1 的行，主模板
-- 在 template_seen_instances 存在至少一条 truncated = 0 记录时原因记为
-- target_not_indexed，没有任何已走过函数体的实例时记为
-- dependent_uninstantiated，并在增量切换时同步刷新。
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
-- 模板实例旁路表三张（schema v22）：模板体里的依赖调用按实例认目标。三张表
-- 都按贡献条目归属（entry_id 外键级联）：提交段按条目整批替换（先清该条目
-- 的旧行再插新行），条目退役或文件抹除时随之清空。
-- template_call_evidence：某个条目见到的每个实例的函数体里，主模板依赖调用
-- 站点上解析到的精确目标；is_virtual 区分静态调用与交给派发分析的虚调用；
-- static_receiver_key 在虚调用上记录该实例接收者真实的静态类型记录键；
-- callee_text 与 unresolved_reason 留着站点原文，证据归零时据此补回
-- unresolved_calls 行。连边阶段读它：静态目标连精确调用边并记账，虚目标按
-- 目标虚方法分别同步调用点表里的虚调用点行与静态接收者类型集合。
CREATE TABLE template_call_evidence (
    entry_id            INTEGER NOT NULL REFERENCES contrib_entries(entry_id)
        ON DELETE CASCADE,
    src_id              INTEGER NOT NULL REFERENCES symbols(sym_id) ON DELETE CASCADE,
    site_file_id        INTEGER NOT NULL REFERENCES files(file_id) ON DELETE CASCADE,
    site_line           INTEGER NOT NULL,
    site_col            INTEGER NOT NULL,
    dst_id              INTEGER NOT NULL REFERENCES symbols(sym_id) ON DELETE CASCADE,
    inst_display        TEXT    NOT NULL DEFAULT '',   -- 实例的可读写法，一实例一样
    inst_usr            TEXT    NOT NULL DEFAULT '',   -- 实例唯一编号
    callee_text         TEXT    NOT NULL DEFAULT '',
    unresolved_reason   TEXT    NOT NULL DEFAULT '',
    is_virtual          INTEGER NOT NULL DEFAULT 0,
    static_receiver_key TEXT    NOT NULL DEFAULT '',   -- 虚调用实例接收者的静态记录键
    PRIMARY KEY (entry_id, src_id, site_file_id, site_line, site_col, dst_id, inst_usr)
) WITHOUT ROWID;
CREATE INDEX template_call_evidence_site ON template_call_evidence(
    src_id, site_file_id, site_line, site_col);
CREATE INDEX template_call_evidence_dst ON template_call_evidence(dst_id);
CREATE INDEX template_call_evidence_file ON template_call_evidence(
    site_file_id);
-- template_seen_instances：条目见到的实例清单。truncated 标记因单翻译单元走查
-- 预算用尽而没有走进函数体的实例（查询面的首行提示与单实例过滤读它；被截断
-- 的实例既不产出证据，也不在分析层落下虚调用点）。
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
-- template_inst_calls：调用者使用项目模板实例的调用点。callers 的实例标注与
-- 按实例过滤读它；派发提交段整表读取后按调用点建实例映射。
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
-- 回调形参行为证据表（schema v22）：函数 F 的第 N 个形参被存储或被转交的原始
-- 证据，一条站点一行。entry_id 是按编译条目归属与替换的身份（主文件与命令
-- 摘要经 contrib_entries 映射）；同一头文件函数被多个读者看到时，每个条目
-- 各记自己的行；条目重读或退役时按 entry_id 整体替换或删除。owner_id 指向
-- 函数符号（符号死亡即级联删除）；inst_usr 是产出这条证据的函数实例编号
-- （与 template_inst_calls.inst_usr 同源），空串表示非模板函数或模板模式体
-- （该函数全部实例共用的父节点）；file_id 是证据站点所在文件（通常是定义
-- 该函数的头文件），头文件改写时按 file_id 清除。mode 是封闭枚举：1 表示
-- 形参被存储（写入字段、构造函数初始化列表、容器、全局槽、结构体成员、聚合
-- 构造或 lambda 捕获），2 表示形参被转交（作为实参传给其它调用）。转交
-- 目标可解析时 related_key 是目标函数唯一键、related_param 是目标形参位
-- （0 起），related_inst_usr 是目标模板实例编号；目标是普通函数或显式特化时
-- 保留 related_key 与 related_param，related_inst_usr 为空串；界外或未解析
-- 目标时 related_key 为空串、related_param 为 -1、related_inst_usr 为空串。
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
-- 回调交付事实表（schema v22，站点粒度、主体粒度）：一行读作“调用者 src_id
-- 在（site_file_id, site_line, site_col）这个调用点上，把目标 dst_id 交给了
-- callee_id 的第 param_index 个形参，依据是主体 inst_usr 的来源位
-- source_bits”。inst_usr 与 callback_param_evidence 用同一套事实主体：空串是
-- 接收方函数的通用主体（非模板函数或模板模式体），非空是某个实例；
-- source_bits 是该主体在该调用点实际生效的来源位（0x02 被调用、0x04 被存储、
-- 0x08 被转交的并集）。主键前四列（src_id, dst_id, site_file_id, site_line）
-- 就是 callback_reg 边的自然键：边表的身份只到行，比行更细的事实存在这里，
-- 行为来源的 callback_reg 边是本表按这四列分组、来源位按位或的行粒度投影，
-- 同一趟派发提交里先清后写；站点文件按文件重写时，本表该站点文件的行随该
-- 文件的 callback_reg 边一起在 purge_file 里清除，同生同灭。起点、目标、
-- 接收方外键到符号并级联，站点文件外键到文件并级联，与边表一致；不引用
-- 自增的边编号。平台名单来源的边不写事实行（它的事实本来就在 call_sites
-- 的被调名、被调是否声明在界外与实参目标里）。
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

## 3. 位域字典（成文契约，不是表）

`symbols.flags`：

| 位 | 含义 |
|---|---|
| 0x01 | is_struct（kind 为 record） |
| 0x02 | is_union（kind 为 record） |
| 0x04 | is_template（主模板） |
| 0x08 | is_partial_specialization（偏特化） |
| 0x10 | is_virtual（方法） |
| 0x20 | is_pure_virtual（纯虚） |
| 0x40 | is_static（方法/变量） |
| 0x80 | is_constexpr |
| 0x100 | is_const（方法 —— 同时也是 `\|c` 这个 unique_key 后缀） |
| 0x200 | external_body（符号体位于被索引根之外） |
| 0x400 | is_final（record —— C++ 的 final，证据是 CXXFinalAttr 子游标） |
| 0x800 | from_cxx（库里该行的显示拼写来自 C++ 翻译单元；增量批里只有 C 发射者时不覆写 `param_types` 与该位） |

`edges.attrs` 对 `extends`：位 0-1 为访问级别（0 public、1 protected、
2 private），位 2 为 is_virtual。对 `calls`：位 0-2 为派发方式
（0 直接调用、1 成员调用、2 疑似虚派发），位 3（`0x08`）标示包含普通
非依赖调用来源，位 4（`0x10`）标示包含模板实例证据来源；同一行上普通
调用与模板依赖调用指向同一目标时两位按位或保留，增量定点清理与单实例
查询过滤据此避免误删或误滤普通调用边。对 `specializes`（若该探针落地）：位 0-3 存
模板实参个数。对 `uses`：位 0-2 存产生这条边的声明点类别（0 字段、
1 形参、2 返回、3 局部变量、4 变量）；当同一行上一个参数与返回类型
引用同一个 record 时，该站点折叠（occurrences 计重复次数），attrs
按遍历顺序保留第一个类别（先是返回，再是形参，最后是局部变量）。对
`indirect_calls`：位 4-5（`0x10` / `0x20`，掩码 `0x30`）存解析档位——
`0x10` 目标唯一（把握 0.8）、`0x20` 有界多目标之一（把握 0.7）；查询
按这些属性位判档，绝不按把握数值猜语义。对 `virtual_dispatch`：位 0-2
存派发方式，位 3（`0x08`）为推断证据，位 4（`0x10`）为家族级回退。对
`callback_reg`：位 0-3（掩码 `0x0F`）存来源位——`0x01` 平台系统接口名单
（被调名字在名单里且被调函数的声明在项目根之外，即 `call_sites.callee_external`
为 1；项目内的同名函数不算平台接口，它的调用点照常解析成库内符号，回调边由
行为归纳而来）、`0x02` 行为归纳（形参在函数体内被调用）、`0x04` 行为归纳
（形参被存储）、`0x08` 行为归纳（形参被转交）；同一行多来源按位或合并。
派发提交段把
`call_sites.callee_param` 的被调用事实与 `callback_param_evidence` 的存储、
转交证据按事实主体（函数符号，实例编号）合并：空实例是非模板函数或模板
模式体，作为该函数全部实例的父节点。事实主体的枚举规则只有一条：通用主体
是一个节点，每个实例编号各是另一个节点；一个调用点的节点是通用主体加它按
`template_inst_calls` 实际调用的全部实例，一个事实主体的节点是通用主体加它
自己。读取一个主体形参位的生效来源位就是把它的节点的位并起来，所以实例的
位是通用位并上实例自己的位。转交关系按目标主体（目标函数符号，
related_inst_usr）求反向闭包：目标形参按这条读取规则被认定为回调形参时，
转交来源节点获得转交来源位（空实例来源加到父节点，非空实例只加到该实例
节点）。边发射时对每个调用点取它的节点，逐形参位解析实参目标（直接目标键、
实参槽锚点或返回槽），对每个位非零的（节点、形参位、目标）写一行
`callback_handoff_sites` 交付事实；行为来源的边就是事实按（起点、目标、文件、
行）分组、来源位按位或的投影，同一趟里先清空事实表再写事实、先清回调边再写
边，所以边与事实不会不一致。显式可调用类型形参转给未解析目标时按回调形参
处理，模板依赖类型形参转给未解析目标不产生证据。平台名单来源的边只记边，
它的事实本来就在 `call_sites` 的被调名、被调是否声明在界外与实参目标里，
按自然键能回到调用点。
第 8 种边在每次派发提交时整类清除后重发，故其 `occurrences` 恒为 1，不随
重索引累加。

回调注册边的证据贡献条目不在边上另存：查询时按边的自然键（起点、目标、
站点文件、站点行）读 `callback_handoff_sites`，与 `callback_param_evidence`
按 `owner_id = callee_id`、`param_index`、`inst_usr` 连接（事实主体对事实
主体），再按 `entry_id` join `contrib_entries` 得到条目主文件与命令摘要；取回
后只保留模式对应的来源位（`callback_source_bit_of_mode`）包含在同一主体事实
行来源位并集里的证据行——通用证据只由通用事实行带出，实例证据只由同实例的
事实行带出，过滤按这个调用点、这个主体实际生效的来源位做，不按整条边的属性
做。被调用位的证据仍不进溯源（它的事实是 `call_sites.callee_param`）。需要按
单个主文件或单个条目查看时在查询层按这两项过滤，存表时保留全部活条目的并集
而不静默择一。

同一站点行被多次观察时的属性位合并规则（`cg::db::merge_edge_attrs`）：
回调注册边把来源位（`0x01`-`0x08`，掩码 `0x0F`）按位或进已有值；调用边
把“普通调用来源”（`0x08`）与“模板实例证据来源”（`0x10`）两个位按位或
进已有值，调用边的其余位与其他边类型一律保持先写者胜；站点内去重账本、
边行冲突更新与定点插边三处同一条规则，关波与开波两种建库方式因此落出
同一行值。

`callback_param_evidence.mode` 是封闭枚举：`1` 表示形参被存储，`2` 表示
形参被转交；转交目标可解析时填目标函数唯一键与目标形参下标（0 起），目标
为模板实例时另填目标模板实例编号，普通函数与显式特化的 `related_inst_usr`
为空串；界外或未解析目标时 `related_key` 为空串、`related_param` 为 `-1`、
`related_inst_usr` 为空串。同一站点下不同实例、不同目标的原始观测各占一行，
主键包含来源实例与转交目标三元组，不按站点撤掉或丢弃冲突目标。该表与“形参
被调用”的 `call_sites.callee_param` 分开存放：后者仍由调用点表承载（没有
实例列，按通用模式记到空实例主体），读取时若需合并两类回调形参事实，由查询
层统一拼读，不把被调用抄进本表。

`call_sites` 里由模板实例产出的虚调用点：一个模板调用点被多个实参类型
实例化成不同虚方法时，按 `(caller_id, file_id, line, col, callee_key)`
各自独立成行（每行各自保有该目标虚方法的 `callee_id`、`callee_name`、
`callee_ns`、`callee_parent`、`callee_sig`、`callee_const`、`method_id`、
`method_key`，与实例入库先后次序无关）。只有命中同一目标虚方法的多个
实例会在该行合并 `receiver_static` 静态接收者类型集合；实例新增、缩减
或归零时，按目标虚方法分别重算存活行的静态接收者类型集合，或删除失去
全部实例支撑的对应行。

## 4. 版本管理与迁移

当前版本：**22**。每次打开都会检查 `meta.schema_version`。

- **项目尚未发布期间不维护任何跨版本迁移。** 全新数据库一步以当前
  版本创建；`schema_version` 不匹配的既有数据库——无论偏旧、偏新还是
  缺失——都会被拒绝，并给出明确报错，建议执行 `ccg index --force`
  （该命令会重建文件）。
- 出现不兼容的 DDL 变更，或某次抽取变更会在源文件未变的情况下改动
  已存储的行时，提升版本号。发布之后，再评估对纯增量变更做自动迁移；
  在那之前重建是唯一路径。

## 5. 写入路径形态（全部经 sqlpp23，探针实证）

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

预编译语句每个 `GraphStore` 只创建一次并复用；一个 TU 批次的整个导入
在单个事务内运行（经连接执行 `BEGIN` … `COMMIT`），这也是 SQLite 为
批量装载提供的最大性能杠杆。

**语句风暴之前的批量去重（v7）。** 每个 TU 都会重新产出其 include 闭包
中的每个声明，因此原始写入流带着一个巨大的常数因子——大量完全相同的
行。阶段 A 在内存中按 `unique_key` 折叠批次：插入顺序 = 首次出现顺序
（因此 `sym_id` 与串行运行一致），列负载 = 最后一次产出（与预编译
upsert 的最后一次刷新一致）。阶段 B 按
`(src,dst,type,site_file,site_line)` 折叠：`occurrences` 求和，
`attrs` 只在调用边上把两个来源位按位或进去、其余保持先写者胜，
`confidence` 先写者胜（与上面 INSERT-DO-NOTHING +
`occurrences = occurrences + ?` 的形态一致）。只有折叠后的行才碰
SQLite；在参考语料上实测，符号语句减少约 17.6 倍，边语句减少约
7.2 倍。

**失败记录（v7）。** 一个失败的 (file, digest) 条目写入一行 `failures`
（insert-do-nothing + 按键更新，与 fingerprints 如出一辙）；成功的作业
删除自己的行，摘要退役时对这些行的修剪与 `fingerprints` 完全一致。
这些行驱动 §7 中第一轮（pass-1）的跳过决策。

## 6. 体积经济性分析（100k LOC 代码库）

假设（按参考语料的形状校准）：约 300 个 TU，约 900 个不同文件（头文件 +
源文件），约 18k 个定义级符号（约 8k 个自由函数、约 4k 个方法/构造/
析构、约 1.5k 个 record、约 2.5k 个字段、约 1k 个枚举+枚举项、约 1k
个变量/别名），约 50k 个边站点（约 45k 个 calls、约 1.5k 个 extends、
约 1.5k 个 overrides、约 2k 个 alias/friend），约 15k 行 include。

被驻留（INTERNED）的内容（在 `str` 中只存一次，按 id 引用）：

| 内容 | 去重后 ≈ | 平均字节 | 原因 |
|---|---|---|---|
| 非限定名 | 12k | 18 | 跨 TU/命名空间/边重复 |
| unique_keys | 18k | 45 | 被 symbols 引用 + 内存去重 |
| 命名空间路径 | 300 | 14 | 大规模重复 |
| 文件路径 | 900 | 70 | 单项最大的收益：否则每条路径会出现在它拥有的每个符号/边/站点上 —— 20-60 倍重复 |
| include 目标 | 3k | 24 | 按包含者重复 |

字典 ≈ 34k 行 × 约 40 B 负载 + 索引开销 ≈ **2.0 MB**。

被内联（INLINED）的内容（从不驻留 —— 逐列说明理由）：

- `sig_hash`：一个 64 位整数取代每个函数类符号上的签名文本（约 13k ×
  约 45 B 的参数文本 → 各 8 B；完整的 `param_types` JSON 只用于展示
  （解析不读它），约 13k × 约 30 B）。
- `line`/`col`/`flags`/`attrs`/`occurrences`/`confidence`：定长整数；
  对整数做驻留毫无意义。
- `content_hash`：按构造方式天然每文件唯一 —— 驻留只会为每个文件多加
  一行。
- `meta.value`、`last_error`、两个 JSON 列：天然单次出现或稀疏。

行数预算与总量（单行数字含 SQLite varint 头 + 页内余隙；把它们当作
数量级预算看待，将在大型参考语料上重新实测并更新此处数字）：

| 表 | 行数 | ≈ 字节/行 | ≈ 总量 |
|---|---|---|---|
| str | 34k | 60 | 2.0 MB |
| symbols | 18k | 75（约 13k 行另有 +30 JSON） | 1.8 MB |
| edges | 50k | 50 | 2.5 MB |
| includes | 15k | 30 | 0.5 MB |
| files | 900 | 110 | 0.1 MB |
| 索引（5 个符号 + 3 个边 + 2 个 str + 1 个 include） | — | — | ~2.5 MB |
| **ccg.db 总计** | | | **~9-10 MB** |

不做驻留的反事实：文件路径内联在符号/边/站点上（约 70k 个引用 ×
70 B = 4.9 MB，对比 0.06 MB 的 id + 0.06 MB 的字典条目），签名内联
两份（符号 + 解析），总量会落在 15-17 MB 附近 —— 驻留设计节省约
40% 的字节，但二阶效应更重要：INTEGER id 让每个热查询（名字 → 符号，
符号 → 边）都变成索引整数连接而非 TEXT 扫描，且按构造去重让重建
索引绝不会重复存储任何东西。

边的经济性：每个站点（SITE）一行（而非每次观察一行），上限由代码中的
真实调用点决定；occurrences 计数器把同一站点的重复观察（每个包含某
头文件的 TU 都会重新看到其中的调用）折叠成一个整数而非一行 —— 在
头文件占比高的语料上，这就是 5 万行与 20 万多行边记录的差距。

## 7. 增量重建索引策略（按文件替换 + include 闭包）

对既有数据库执行 `ccg index` 默认为增量（INCREMENTAL）；`--full`
（或全新数据库）重新解析一切。验收性质：对任意编辑序列，
incremental(db) 与对最终树状态从零开始的完整重建索引在每个表上都
相等（计时与 meta 列豁免）；ctest 套件在 sample2 夹具上用归一化的、
剔除存储顺序 id 的比较钉死这一性质。

### 新鲜度：构建系统语义（fingerprints 表）

对每个被跟踪文件，取 stat 的 mtime/size 与每个 compile-db 条目的
命令摘要：

1. 快速路径（FAST PATH）—— stat 同一性（mtime + size）未变且命令摘要
   未变且 `parse_status = ok` → 跳过。O(stat)，不做哈希。
2. stat 变化（STAT CHANGED）—— 重新解析前先用 sha256 对照
   `files.content_hash` 确认：一次 checkout 或分支切换会改动所有
   mtime 而内容不变，重新解析整个语料要花几分钟而确认只需几秒。
   内容相同 → 跳过，刷新 stat。换句话说，仅改 mtime 的 `touch`
   永远不会触发重新解析；改动文件的内容才会。同一规则也管辖被失败
   跳过的 TU 的主文件：它的 stat 变动会用 `failures.content_hash`
   重新确认，因此 touch 保持失败跳过，只有内容编辑才强制重试。
3. 命令摘要变化（COMMAND DIGEST CHANGED）—— 无论内容如何都算过期：
   这是 compile_commands.json 的结构化差异（Release 库覆盖 Debug 库时
   即使所有哈希都匹配也必须重新解析）。摘要取自规范化后的重放 argv，
   因此 cmake 以任意条目顺序重新生成数据库不会改变任何东西。退役
   （RETIRED）摘要（命令改变、条目删除）的行在每次索引运行时都被
   修剪，所以该表始终恰好持有从零完整索引会写入的那些指纹。
4. `--paranoid` —— 跳过 stat 捷径，对每个文件做哈希；堵住保留 mtime
   的复制这条边路。没有指纹行（运行中途崩溃）或状态非 ok 同样意味着
   过期。
5. 重复 TU（主文件相同 + 摘要相同）共享一次解析。
6. 大小写漂移（CASE DRIFT）—— 某条目的主文件对不上存储的精确拼写、
   但折叠后命中它（ASCII 大小写折叠，并经
   `std::filesystem::equivalent` 确认为同一文件，因此 POSIX 上真正
   互异的大小写互异文件仍然保持互异）时复用该文件行：存储的拼写被
   刷新，本次运行会对每个被跟踪文件重新解析并重写，因为唯一键内嵌
   路径文本 —— 这正是对重新拼写后的 compile db 做全新完整索引会得到
   的状态。没有这条规则，重新拼写的数据库会复制它碰到的每个文件行
   （并经由新拼写的游标路径复制每个头文件子图）。修复前运行留下的
   折叠重复行会在下一次运行开始时被治愈（合并，最小 id 保留该行）
   —— 包括 `--full`。
7. 此前失败（PREVIOUS FAILURE，v7）—— 逐条目的 `failures` 行取代了
   旧的 "files.parse_status != ok" 重试闸门。以下情况该条目重试：没有
   行（历史 Ok 或从未尝试）、其引擎令牌、模块供给代、抽取根集合或
   记录的依赖闭包发生变化、主文件的 stat/哈希与记录的失败尝试不一致、
   某个瞬时类别的 `retry_after` 已到期，或该条目被播种 / 使用
   `--force`。否则就是失败跳过（FAILURE SKIP）：它计为失败、不产生
   解析作业、不判该文件的符号死刑、也不播种 include 闭包。记录的
   依赖闭包是合并（MERGED）而非覆盖：一次重试的失败通常算出空闭包，
   因为失败 TU 的 `includes` 行在上次失败时已被清空，所以空快照保留
   原有路径（新快照则做并集，同一路径取新 stat）。保留的路径按其当前
   stat 重新编码，因此记录随本次重试前进到当前世界，而不是永远重复
   触发；之后对某个保留头文件的修复仍会把该 TU 拉进 `reached` 并重试
   它。依赖路径按 stat 比较：仅 touch 某个保留依赖的 mtime 确实会触发
   一次重试（随后记录新 stat）。内容哈希复查只针对主文件：不改字节
   仅 touch 主文件永远不会重试。判死刑的决定是按文件（FILE）粒度 ——
   任何存在存活 Ok 条目（本轮成功的兄弟摘要，或全新的历史 Ok 条目）
   的文件都保留其符号；只有所有存活条目都失败的文件才被清除。
   `files.parse_status` 同样是整文件聚合（任一存活条目为 Ok 即为 Ok）。
   正是这条规则阻止了一条损坏的 compile-db 条目升级成全语料重新解析
   （参考语料：11 个失败 TU，其中 3 个有成功的兄弟条目，此前是 679
   个 TU / 244 秒的空转）。

### 脏集合与扩张

直接脏（Direct-dirty）= 新鲜度检查标记的主文件 + 内容发生变化的每个
被跟踪文件（头文件同样经过 stat 与哈希确认）+ 从磁盘删除的文件 +
离开 compile db 的源文件（TU 集合增量：从构建中移除、
EXCLUDE_FROM_BUILD、不再传入 compile db）。直接脏的主文件与内容脏的
头文件一样是重写（REWRITE）种子：它自己的站点行（edges、includes）
必须清除并重写，否则一次函数体编辑会在符号 upsert 刷新时留下编辑前
的行号。该集合沿记录的 `includes` 表扩张：任何传递 include 闭包碰到
脏文件的 TU 都是脏的（include 目标先按包含者目录连接解析，再做保守的
路径后缀匹配；一个目标匹配多个文件时解析到全部）。force 模式下每个
被跟踪文件都是重写种子，这正是 `--full` 等价于原地重建数据库的原因。

### 替换、覆盖与出现计数器

出现计数器数的是观察者（OBSERVERS）—— 闭包包含该站点文件的那些 TU
—— 因此一个文件的站点边只有在其 TU 覆盖完整（COMPLETE）时才被清除
并重写：反向扩张会到达它播种的一切的每个观察者，所以重写集合中的
每个文件的所有观察者都在本批里（或者它是全新文件）。未到达的文件
保持其行不动；它们的内容与观察者集合都没变，所以已存储的行已经等于
完整重建索引会写入的内容。第二遍解析吸收来自 include 编辑、新增 TU
与删除 TU 的观察者集合变化，不重解析边引用了被清除符号的 TU（干净
文件里的站点等观察它的翻译单元下次重新解析）。失败与磁盘缺失的主
文件像被删除的条目一样播种其前向 include 闭包：它们曾经观察过的一切
都失去它们的出现增量，于是其余观察者重新解析，计数器也不再数这个
死 TU。同样的观察者退出播种也覆盖主文件解析重数
（PARSE-MULTIPLICITY）变化：出现计数器按每个
(main, command digest) 解析计一次增量，因此当主文件的存活条目数变化
时 —— 两条分叉重复条目中的一条被删除（每条幸存摘要仍然匹配，所以
没有这条规则时运行会报告全部跳过，被删的解析永远成为一个幽灵
观察者）、新增第二条分叉条目、或最后一个条目消失而另一个 TU 仍包含
该文件 —— 主文件的前向闭包重新覆盖，计数器只从存活条目集重建。纯
摘要替换（条目数不变）被排除在外：解析次数没变，主文件自身的重新
解析已覆盖其站点。整波是只读的，所以 `--dry-run` 会执行它（解析脏
集合）以报告精确计划。

删除语义：磁盘上不存在的文件、compile db 中不存在的源文件、以及不再
被任何内容 include 的头文件，由孤儿清扫（沿 includes 表从当前 TU
主文件做前向可达）抹除 —— 对同一棵树 + 数据库做完整重建索引不会创建
任何这样的行。重新解析失败的 TU 被记录为失败并清除其先前的行，与
全新索引不会产出任何行一致；它的 files 行仍记录解析时所针对字节的
content hash，恰是全新完整运行会哈希的值。解析器把重写覆盖文件的
每个运行前符号退役（阶段 A 会复活它重新 upsert 的一切），因此不会有
任何边解析到同一事务要删除的行上。

延迟边解析：调用边只认精确匹配（名字、父类、命名空间、签名哈希与
`const` 属性全部对上），不按名字猜测。类型别名边与使用边的目标按声明
取身份：目标看得到定义时边直接带目标的精确键（类型别名的目标可以是
记录、枚举或另一个别名），只有项目内的前置声明才带着名字元数据进入
这里的按名解析。按名解析对覆写（`overrides`）、类型别名（`type_alias`）、
使用（`uses`）这几种延迟边分两档：名字、父类、命名空间、签名全匹配
（把握 1.0），或名字与父类相同且命名空间尾部匹配（把握 0.7）；两档都
不中就是解析不到，不按裸名认库内唯一同名的符号。候选符号的类别必须
等于目标元数据里取自声明的类别（类型别名边是记录或枚举，使用边恒为记
录）；候选的定义文件不在发射这条边的翻译单元之内时，别的文件里若有
同身份的另一份定义就不选它，这个判定也只在同类别候选里做：C 语言惯
用的同名句柄（`typedef struct lua_State lua_State;`）的别名与记录只差
类别，别名不会成为它自己的类型别名边的目标。目标就是别名自己这个符号
时（同一作用域里重复声明的同名别名）不发边、不计丢弃。清除符号让某个
裸名的候选从多个剩到一个，不是任何边得以解析的依据。类型别名边的目标
取不到声明（内建类型、函数类型、模板形参）或声明在项目根之外时不发
边，在提取阶段计一次目标在项目之外的丢弃，不进 `unresolved edges
dropped`；这类丢弃按本次运行解析过的翻译单元求和，报在索引摘要的
`edges dropped, target outside project: N` 一行里。目标是从类模板的
成员实例化出来的别名或枚举时（类模板实例的成员别名、成员枚举）也不发
边——库里只有模板里写出来的那一份——目标在项目之内，不计丢弃。

路径同一性：抽取出的路径被逐段重新拼成磁盘上的实际大小写，然后恢复
本次运行的根前缀（上文大小写漂移规则 6：被统一重新拼写的树仍会收敛
到当前拼写），因此 `-I` 拼写与文件字段大小写不一致的 compile db 对
每个物理文件只产生一个同一性 —— 唯一键内嵌路径，两种拼写会铸造出一
个连 `--full` 都无法治愈的重复子图（两种拼写总会再次出现）。大小写
敏感（Case-SENSITIVE）文件系统保持折叠后相同的互异文件互异：一个
目录持有两个仅大小写不同的条目时，两种拼写都原样保留。

删除也牵动哈希簿记：一个此前已索引、随后从磁盘消失的主文件保留其
（失败的）行但失去其 content hash —— 对那棵树做全新完整运行从未哈希
过该文件，旧哈希背后的字节也已不存在。

已知边界（已有文档记录）：来自干净文件、本可对本次运行新增（ADDED）
符号重新解析的边不会被重试 —— 认不出目标的调用点只把被调表达式文字
与原因写进 `unresolved_calls`，没有可供重新解析的目标元数据，要等观察
它的翻译单元下次重新解析；等价性套件的加文件用例因此新增一个独立 TU。
删除方向同理：干净文件里的延迟边即使因清除而重新满足解析条件，也要
等观察它的翻译单元下次重新解析才重新发射，本次运行不做补救。

## 8. 查询支撑形态

- 分层查找（CLI.md §matching）：`symbols_name`；限定名/命名空间过滤
  本身在内存中对已解析的行进行（v6 的 `symbols_ns` 索引没有查询消费
  者，v7 中已删除）。子串层 = `str.s LIKE '%x%'` 连接到 symbols
  （str 很小）；模糊层 = 从子串层取候选，在进程内打分（大小写/分隔符
  不敏感的相似度）—— 这个规模不需要 FTS。
- callers/callees：上游用 `edges_dst`；下游用 `edges_site` UNIQUE 索引
  最左的 `src_id` 前缀（单独的 `edges_src` 索引已在 v7 删除 —— 计划器
  从未选过它），按 (src,dst) 聚合 `MIN(site_line)`、
  `SUM(occurrences)`。
- impact 广度优先搜索：对每个前沿重复 callers/callees 查询；有深度
  限制；已访问集在内存中。
- trace：用同样的邻居查询做双向广度优先搜索。
- include 环（将来的 `check`）：对 `includes` 的递归 CTE，连接
  `files`+`str`，限定为项目内部、非尖括号目标。
- stats：对预置的 kind/type 查找表做 GROUP BY 连接。
