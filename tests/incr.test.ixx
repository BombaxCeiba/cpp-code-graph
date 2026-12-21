export module cg.test.incr;

// 真增量等价套件：对 tests/fixtures/sample2 上的一串
// 编辑，incremental(db) 必须等于对同一最终树状态
// 从零全量重索引——除存储顺序产物外行行相同
// （sym/file/str id、edge rowid），规范化比较
// 把它们排除。场景：单 .cpp 体编辑、文件中部
// main 编辑加一条调用边（点位行挪动）、main 新增一行
// `#include`（点位行挪动 + 观察者集合变化）、每个 TU 都
// 包含的头文件、文件增、文件删、删编译数据库条目但保留文件
// （TU 集合变化 + 悬空边）、改名、主文件专属头文件的破坏 + 治愈
// （失败 TU 观察者退出 + 恢复 + 治愈后编辑）、重复
// TU 条目、仅 mtime 触碰、保 mtime 编辑对 --paranoid、
// 编译命令摘要变化、--dry-run 写自由，以及 --dry-run
// 计划计数与真实运行一致（parses 与 purgedFiles），外加
// 缺陷修复回归：清除与存活类同名的死类后增量库
// 与全量重建行行相同，覆盖主文件定义与
// 头文件内联两种死类、分歧重复条目改变 main 的
// 解析多重性（增与删）、先前已索引的 main
// 消失（行变 Failed、内容哈希清空），以及 -I 拼写
// 与文件字段大小写不一致的编译数据库（每文件一身份、
// 无重复子图），外加 modules 语料的 import 闭包：编辑模块
// 接口（改导出面）后 import 它的消费 TU 必须进闭包重解析
// （import=modules 时代的包含），增量库与全量重建逐位等价，
// 以及类型别名边目标按声明取身份的增量等价（改掉目标的定义体、把目标
// 挪到另一个命名空间后边随之变化），以及清扫复活的行生命周期：退役条目触发可达性清扫删掉的
// 头文件行，在新 TU 重新包含同一路径时按首见语义复活
// （符号重挂、提交零外键失败、票账无零票行），外加覆盖
// 末日对账的两档口径：部分观察者重读不得冤判别的条目仍在
// 发射的行（票账与调用落点仍与全量参照相同）、发射者真离
// 开的行照判真死（对账域不得收窄）。

import std;
import cg.util;
import cg.clang;
import cg.db;
import cg.analysis;
import cg.graph;
import cg.cli;
import cg.test.harness;

namespace
{

    using R = cg::test::Result;
    namespace fs = std::filesystem;
    namespace db = cg::db;

    constexpr std::string_view fixture_dir = CCG_SAMPLE2_DIR;

    // dispatch 夹具根：特化摘要翻转语料（spec-digest-flip）的端到端
    // 等价用例从它取源文件。
    constexpr std::string_view dispatch_fixture_dir = CCG_DISPATCH_FIXTURE_DIR;

    // ---------------------------------------------------------------- 辅助工具
    // --

    [[nodiscard]]
    auto read_file(const fs::path& p) -> std::string
    {
        std::ifstream      in{p, std::ios::binary};
        std::ostringstream buf;
        buf << in.rdbuf();
        return buf.str();
    }

    void write_file(const fs::path& p, const std::string& text)
    {
        std::ofstream out{p, std::ios::binary | std::ios::trunc};
        out << text;
    }

    /**
     * @brief 保 mtime 的等长单字节变异：anchor 首现处偏移 2 的字符改
     *        'X' 写回，再把 mtime 还原成编辑前读数。
     *
     * @internal stat 快路径（mtime + size）看不见这种编辑——它正是
     * --paranoid 全量哈希扫描与显式种子要闭合的盲区；label 只进
     * check 消息以区分调用用例。
     */
    void mtime_blind_edit(
        R&               r,
        const fs::path&  victim,
        std::string_view anchor,
        std::string_view label)
    {
        std::error_code   ec;
        const auto        saved_mtime = fs::last_write_time(victim, ec);
        std::string       text = read_file(victim);
        const std::size_t hit = text.find(anchor);
        cg::test::check(
            r,
            hit != std::string::npos,
            std::string{label} + " comment found");
        if (hit != std::string::npos)
        {
            text[hit + 2] = 'X'; // same length, same mtime, different bytes
        }
        write_file(victim, text);
        fs::last_write_time(victim, saved_mtime, ec);
    }

    void append_file(const fs::path& p, const std::string& text)
    {
        std::ofstream out{p, std::ios::binary | std::ios::app};
        out << text;
    }

    void copy_tree(const fs::path& src, const fs::path& dst)
    {
        std::error_code ec;
        (void)fs::remove_all(dst, ec);
        fs::copy(src, dst, fs::copy_options::recursive, ec);
    }

    // 编译数据库手术：删掉文本含 `needle` 的条目（夹具把
    // "file" 字段写在 "command" 前，首个命中即该条目的
    // file 行）。
    [[nodiscard]]
    auto drop_db_entry(const std::string& text, std::string_view needle)
        -> std::string
    {
        constexpr std::size_t npos = std::string::npos;
        const std::size_t     hit = text.find(needle);
        if (hit == npos)
        {
            return text;
        }
        const std::size_t begin = text.rfind('{', hit);
        const std::size_t end =
            text.find('}', hit); // this entry's closing brace
        if (end == npos || begin == npos)
        {
            return text;
        }
        if (text[end + 1] == ',')
        {
            // 非末条目：删条目连同其尾随逗号
            return text.substr(0, begin) + text.substr(end + 2);
        }
        // 末条目：连它前面的逗号一起删
        const std::size_t comma = text.rfind(',', begin);
        return text.substr(0, comma) + text.substr(end + 1);
    }

    // 编译数据库手术：在闭括号前追加一个条目对象。
    [[nodiscard]]
    auto add_db_entry(const std::string& text, std::string_view entry)
        -> std::string
    {
        const std::size_t close = text.rfind(']');
        const std::string body{entry};
        std::string       prefix = text.substr(0, close);
        if (prefix.find('{') != std::string::npos)
        {
            prefix += ',';
        }
        prefix += "\n  ";
        return prefix + body + "\n" + text.substr(close);
    }

    struct RunOpts
    {
        bool force = false;
        bool dry_run = false;
        bool paranoid = false;
        bool defer_dispatch = false;
    };

    [[nodiscard]]
    auto index_tree(
        const fs::path& tree,
        const fs::path& db_file,
        const RunOpts&  o = {}) -> cg::graph::IndexSummary
    {
        const std::string       cdb = (tree / "compile_commands.json").string();
        const auto              commands = cg::clang::load(cdb, {});
        db::GraphStore          store{db_file.string()};
        cg::graph::IndexOptions opt;
        opt.roots = {cg::util::norm_path(tree.generic_string())};
        opt.force = o.force;
        opt.dry_run = o.dry_run;
        opt.paranoid = o.paranoid;
        opt.defer_dispatch = o.defer_dispatch;
        opt.progress = false;
        opt.compile_db_path = cdb;
        opt.db_path = db_file.string();
        cg::graph::Indexer indexer{store, std::move(opt)};
        return indexer.run(commands);
    }

    // ---------------------------------------------------- 规范化比较
    // ------------

    // 按内容键投影数据库：每个符号按 unique_key（父按
    // key 链接、文件按路径）、每条边按 (src key, dst key, type, site
    // path, line, attrs, confidence, occurrences)、includes 按包含者路径、
    // files 按 path+status。存储顺序 id（sym/file/str/edge rowid）
    // 从不出现，因为从零全量索引对它们的分配不同。
    struct Normalized
    {
        std::map<std::string, std::string> symbols;
        std::multiset<std::string>         edges;
        std::multiset<std::string>         unresolved_calls;
        std::multiset<std::string>         includes;
        std::multiset<std::string>         imports;
        std::map<std::string, std::string> files;
        std::multiset<std::string>         template_side;
        std::multiset<std::string>         callback_param_evidence;
        std::multiset<std::string>         callback_handoff;
        std::multiset<std::string>         votes;
    };

    /**
     * @brief 把字符串里每次出现的树根路径替换成 "<tree>" 占位符。
     *
     * @internal unique key 与文件路径都内嵌所属树根，而互比的两个库
     * 来自同一棵树的不同临时副本——剥掉树根才能逐位对齐。
     */
    [[nodiscard]]
    auto strip_tree(std::string s, const std::string& strip) -> std::string
    {
        for (std::size_t pos = 0;
             (pos = s.find(strip, pos)) != std::string::npos;
             pos += 1)
        {
            s.replace(pos, strip.size(), "<tree>");
        }
        return s;
    }

    /**
     * @brief 两个 map 的首个差异：值不等或键缺失报 "<missing>"，x
     *        独有的键报 "<extra>"；一致时返回空 pair。
     */
    [[nodiscard]]
    auto first_map_diff(const auto& x, const auto& y)
        -> std::pair<std::string, std::string>
    {
        for (const auto& [key, value] : x)
        {
            const auto it = y.find(key);
            if (it == y.end() || it->second != value)
            {
                return {key, it == y.end() ? "<missing>" : it->second};
            }
        }
        for (const auto& [key, value] : y)
        {
            if (!x.contains(key))
            {
                return {key, "<extra>"};
            }
        }
        return {};
    }

    /**
     * @brief 两个 multiset 的首个计数不一致项：x 中计数不等的值原样
     *        报出，y 独有的值带 " (extra)" 尾注；一致时返回空串。
     */
    [[nodiscard]]
    auto multiset_diff(
        const std::multiset<std::string>& x,
        const std::multiset<std::string>& y) -> std::string
    {
        for (const std::string& v : x)
        {
            if (y.count(v) != x.count(v))
            {
                return v;
            }
        }
        for (const std::string& v : y)
        {
            if (!x.contains(v))
            {
                return v + " (extra)";
            }
        }
        return {};
    }

    /// 文件号到剥树根路径的查找（缺失文件号给 "?"）。
    [[nodiscard]]
    auto path_of_id(
        const std::map<db::FileId, std::string>& file_of,
        db::FileId                               f) -> std::string
    {
        const auto it = file_of.find(f);
        return it == file_of.end() ? std::string{"?"} : it->second;
    }

    // `strip` 是所属树根：unique key 与路径内嵌它，两个库
    // 来自同一树的不同临时副本。
    [[nodiscard]]
    auto normalize(const fs::path& db_file, const std::string& strip)
        -> Normalized
    {
        db::GraphStore store{db_file.string()};
        Normalized     out;

        std::map<db::FileId, std::string> file_of;
        for (const db::FileRow& fr : db::all_files(store))
        {
            file_of.emplace(fr.id, strip_tree(fr.path, strip));
            // 状态与内容哈希：解析所针对内容的哈希
            // 是全量重索引不变量的一部分（失败的
            // TU 与全量运行一样记录其尝试过的字节）。
            out.files.emplace(
                strip_tree(fr.path, strip),
                std::format(
                    "{}|{}",
                    static_cast<int>(fr.status),
                    fr.content_hash.value_or("~")));
        }

        std::map<db::SymId, std::string>     key_of;
        const std::vector<db::FullSymbolRow> rows = db::all_symbol_rows(store);
        for (const db::FullSymbolRow& s : rows)
        {
            key_of.emplace(s.id, strip_tree(s.unique_key, strip));
        }
        for (const db::FullSymbolRow& s : rows)
        {
            const std::string parent =
                s.parent_id.has_value() && key_of.contains(*s.parent_id)
                    ? key_of.at(*s.parent_id)
                    : std::string{"~"};
            out.symbols.emplace(
                strip_tree(s.unique_key, strip),
                std::format(
                    "{}|{}|{}|{}|{}|{}|{}|{}|{}|{}",
                    cg::db::name_of(s.kind),
                    // lambda 符号的 name 内嵌绝对路径（operator()@L<file>:
                    // <line>，external_body 语义）——与键同剥树根，否则两
                    // 个副本树的行名天然不同。
                    strip_tree(s.name, strip),
                    s.ns,
                    s.sig_hash.has_value() ? std::format("{}", *s.sig_hash)
                                           : std::string{"~"},
                    path_of_id(file_of, s.file_id),
                    s.line,
                    s.col,
                    parent,
                    s.flags,
                    s.param_types.value_or("~") + "|"
                        + s.template_params.value_or("~")));
        }
        for (const db::EdgeRow& e : db::all_edges(store))
        {
            out.edges.insert(
                std::format(
                    "{} -> {} | {} | {} | {} | {} | {} | {}",
                    key_of.count(e.src) ? key_of.at(e.src) : std::string{"?"},
                    key_of.count(e.dst) ? key_of.at(e.dst) : std::string{"?"},
                    static_cast<int>(e.type),
                    path_of_id(file_of, e.site_file),
                    e.site_line,
                    e.attrs,
                    e.confidence,
                    e.occurrences));
        }
        for (const db::UnresolvedCallRow& u : store.all_unresolved_calls())
        {
            out.unresolved_calls.insert(
                std::format(
                    "{} | {} | {} | {} | {} | {}",
                    key_of.count(u.src_id) ? key_of.at(u.src_id)
                                           : std::string{"?"},
                    path_of_id(file_of, u.site_file_id),
                    u.site_line,
                    u.site_col,
                    u.callee_text,
                    u.reason));
        }
        for (const db::IncludeLink& link : db::all_includes(store))
        {
            out.includes.insert(
                std::format(
                    "{} | {}",
                    path_of_id(file_of, link.includer),
                    link.target));
        }
        for (const db::ImportLink& link : db::all_imports(store))
        {
            out.imports.insert(
                std::format(
                    "{} | {}",
                    path_of_id(file_of, link.file),
                    link.module_name));
        }
        // 模板实例三张旁路表：符号编号换唯一键、文件编号换剥树根路径；
        // 条目的主文件随行（证据按贡献条目归属）。命令摘要随副本树里的绝对
        // 路径而变，不进投影；同一文件的多个条目仍各算一行。
        for (const db::TemplateSideRow& row : store.all_template_side_rows())
        {
            out.template_side.insert(strip_tree(
                std::format(
                    "{} | entry {} | src {} | site {}:{}:{} | dst {} "
                    "| {} | {} | {} | {} | virt={} | trunc={} | recv={}",
                    row.table,
                    path_of_id(file_of, row.entry_file_id),
                    key_of.count(row.src_id) ? key_of.at(row.src_id)
                                             : std::string{"?"},
                    path_of_id(file_of, row.site_file_id),
                    row.site_line,
                    row.site_col,
                    key_of.count(row.dst_id) ? key_of.at(row.dst_id)
                                             : std::string{"?"},
                    row.inst_display,
                    row.inst_usr,
                    row.callee_text,
                    row.unresolved_reason,
                    row.is_virtual,
                    row.truncated,
                    row.static_receiver_key),
                strip));
        }
        // 回调形参证据表：符号编号换唯一键、文件编号换剥树根路径；条目
        // 主文件随行（证据按贡献条目归属），命令摘要随副本树里的绝对路径
        // 而变，不进投影。
        for (const db::CallbackParamEvidenceRow& row :
             store.all_callback_param_evidence())
        {
            out.callback_param_evidence.insert(strip_tree(
                std::format(
                    "entry {} | owner {} | inst {} | p{} | mode {} | site "
                    "{}:{}:{} | rel {} | rp {} | rinst {}",
                    path_of_id(file_of, row.entry_file_id),
                    key_of.count(row.owner_id) ? key_of.at(row.owner_id)
                                               : std::string{"?"},
                    row.inst_usr,
                    row.param_index,
                    row.mode,
                    path_of_id(file_of, row.file_id),
                    row.line,
                    row.col,
                    row.related_key,
                    row.related_param,
                    row.related_inst_usr),
                strip));
        }
        // 回调交付事实表：符号编号换唯一键、站点文件编号换剥树根路径；实例
        // 编号与来源位随行。它随派发提交整表重写，逐行比对能暴露残留行。
        for (const db::CallbackHandoffRow& row :
             store.all_callback_handoff_sites())
        {
            out.callback_handoff.insert(strip_tree(
                std::format(
                    "src {} | dst {} | site {}:{}:{} | callee {} | p{} | inst "
                    "{} | bits {}",
                    key_of.count(row.src_id) ? key_of.at(row.src_id)
                                             : std::string{"?"},
                    key_of.count(row.dst_id) ? key_of.at(row.dst_id)
                                             : std::string{"?"},
                    path_of_id(file_of, row.site_file_id),
                    row.site_line,
                    row.site_col,
                    key_of.count(row.callee_id) ? key_of.at(row.callee_id)
                                                : std::string{"?"},
                    row.param_index,
                    row.inst_usr,
                    row.source_bits),
                strip));
        }
        // 票表：每个符号的全部投票条目（按条目主文件计；命令摘要同上不进
        // 投影）。
        for (const db::FingerprintRow& fp : db::all_fingerprints(store))
        {
            if (fp.cmd_digest.empty())
            {
                continue; // 无命令摘要的行不是编译条目，从不投票
            }
            for (const db::SymId id :
                 store.contributions_of_entry(fp.file_id, fp.cmd_digest))
            {
                out.votes.insert(
                    std::format(
                        "{} | voter {}",
                        key_of.count(id) ? key_of.at(id) : std::string{"?"},
                        path_of_id(file_of, fp.file_id)));
            }
        }
        return out;
    }

    void expect_equal(
        R&                 r,
        const fs::path&    inc,
        const fs::path&    full,
        std::string_view   label,
        const std::string& strip_inc,
        const std::string& strip_full)
    {
        const Normalized a = normalize(inc, strip_inc);
        const Normalized b = normalize(full, strip_full);

        if (a.symbols != b.symbols)
        {
            const auto d = first_map_diff(a.symbols, b.symbols);
            cg::test::check(
                r,
                false,
                std::format(
                    "[{}] symbols differ at '{}': inc {} vs "
                    "full {}",
                    label,
                    d.first,
                    a.symbols.contains(d.first) ? a.symbols.at(d.first)
                                                : std::string{"<missing>"},
                    d.second));
            return;
        }
        if (a.edges != b.edges)
        {
            cg::test::check(
                r,
                false,
                std::format(
                    "[{}] edges differ: '{}'",
                    label,
                    multiset_diff(a.edges, b.edges)));
            return;
        }
        if (a.unresolved_calls != b.unresolved_calls)
        {
            cg::test::check(
                r,
                false,
                std::format(
                    "[{}] unresolved_calls differ: '{}'",
                    label,
                    multiset_diff(a.unresolved_calls, b.unresolved_calls)));
            return;
        }
        if (a.includes != b.includes)
        {
            cg::test::check(
                r,
                false,
                std::format(
                    "[{}] includes differ: '{}'",
                    label,
                    multiset_diff(a.includes, b.includes)));
            return;
        }
        if (a.imports != b.imports)
        {
            cg::test::check(
                r,
                false,
                std::format(
                    "[{}] imports differ: '{}'",
                    label,
                    multiset_diff(a.imports, b.imports)));
            return;
        }
        if (const std::string d =
                multiset_diff(a.template_side, b.template_side);
            !d.empty())
        {
            cg::test::check(
                r,
                false,
                std::format(
                    "[{}] template side tables differ: '{}'",
                    label,
                    d));
            return;
        }
        if (const std::string d = multiset_diff(
                a.callback_param_evidence,
                b.callback_param_evidence);
            !d.empty())
        {
            cg::test::check(
                r,
                false,
                std::format(
                    "[{}] callback param evidence differs: '{}'",
                    label,
                    d));
            return;
        }
        if (const std::string d =
                multiset_diff(a.callback_handoff, b.callback_handoff);
            !d.empty())
        {
            cg::test::check(
                r,
                false,
                std::format(
                    "[{}] callback handoff facts differ: '{}'",
                    label,
                    d));
            return;
        }
        if (const std::string d = multiset_diff(a.votes, b.votes); !d.empty())
        {
            cg::test::check(
                r,
                false,
                std::format("[{}] contribution votes differ: '{}'", label, d));
            return;
        }
        if (a.files != b.files)
        {
            std::string sample;
            for (const auto& [path, status] : a.files)
            {
                const auto it = b.files.find(path);
                if (it == b.files.end() || it->second != status)
                {
                    sample = path;
                    break;
                }
            }
            if (sample.empty())
            {
                for (const auto& [path, status] : b.files)
                {
                    if (!a.files.contains(path))
                    {
                        sample = path + " (extra)";
                        break;
                    }
                }
            }
            cg::test::check(
                r,
                false,
                std::format("[{}] files differ at '{}'", label, sample));
            return;
        }
        cg::test::check(
            r,
            true,
            std::format("[{}] incremental == full reindex", label));
    }

    /** @brief 全量参照的树与库路径（建与删由一对辅助函数包办）。 */
    struct FullReference
    {
        fs::path tree;
        fs::path db;
    };

    /**
     * @brief 全量参照库：把当前树复制一份、从零索引一次，返回参照的树
     *        与库路径。
     *
     * @internal 比对前还要对参照库另取投影（票账、调用边）的用例走不
     *           了 compare_full_reference 的一次性尾——投影取完、
     *           expect_equal 比完，参照的树与库由调用方删除。sub 用作
     *           副本目录与库文件的名字，同一用例内各步不重名。force
     *           透传 index_tree（播种用例的全量参照要绕过指纹短路）。
     */
    [[nodiscard]]
    FullReference build_full_reference(
        const fs::path&  base,
        const fs::path&  tree,
        std::string_view sub,
        R&               r,
        std::string_view label,
        bool             force = false)
    {
        std::error_code ec;
        const fs::path  tree2 = base / ("tree-" + std::string{sub});
        const fs::path  db2 = base / (std::string{sub} + ".db");
        (void)fs::remove_all(tree2, ec);
        (void)fs::remove(db2, ec);
        copy_tree(tree, tree2);
        const cg::graph::IndexSummary ref =
            force ? index_tree(tree2, db2, {.force = true})
                  : index_tree(tree2, db2);
        cg::test::check(
            r,
            ref.failed == 0,
            std::format("[{}] full reference run is clean", label));
        return {.tree = tree2, .db = db2};
    }

    /** @brief 参照的树与库用完即删（build_full_reference 的配对收尾）。 */
    void drop_full_reference(const FullReference& ref)
    {
        std::error_code ec;
        (void)fs::remove_all(ref.tree, ec);
        (void)fs::remove(ref.db, ec);
    }

    /**
     * @brief 全量参照尾：增量树复制一份做从零全量索引，与增量库比对。
     *
     * @internal 建参照与删参照走 build_full_reference 与
     *           drop_full_reference 一套脚手架，本函数只剩比对本身；
     *           比对前要对参照库另取投影的用例改走
     *           compare_full_reference_with。
     */
    void compare_full_reference(
        R&               r,
        const fs::path&  base,
        const fs::path&  tree,
        const fs::path&  db_inc,
        std::string_view label,
        std::string_view sub = "full",
        bool             force = false)
    {
        const FullReference ref =
            build_full_reference(base, tree, sub, r, label, force);
        expect_equal(
            r,
            db_inc,
            ref.db,
            label,
            cg::util::norm_path(tree.generic_string()),
            cg::util::norm_path(ref.tree.generic_string()));
        drop_full_reference(ref);
    }

    /**
     * @brief 全量参照比对的带额外断言变体：建参照 → 额外断言 →
     *        expect_equal 比对 → 删参照。
     *
     * @internal 比对前要对参照库另取投影（票账、调用边）的等价用例共
     *           用这一套流程；额外断言以模板参数收进来，参照的树与库
     *           路径经 FullReference 递给它们。
     */
    template <typename ExtraChecks>
    void compare_full_reference_with(
        R&               r,
        const fs::path&  base,
        const fs::path&  tree,
        const fs::path&  db_inc,
        std::string_view label,
        std::string_view sub,
        ExtraChecks      extra_checks)
    {
        const FullReference ref =
            build_full_reference(base, tree, sub, r, label);
        extra_checks(ref);
        expect_equal(
            r,
            db_inc,
            ref.db,
            label,
            cg::util::norm_path(tree.generic_string()),
            cg::util::norm_path(ref.tree.generic_string()));
        drop_full_reference(ref);
    }

    // 单编辑场景：基线索引、把编辑应用到树上、增量
    // 重索引，再对编辑后树的副本做从零全量索引，
    // 最后规范化比较。
    void scenario(
        R&                                          r,
        const std::string&                          name,
        const std::function<void(const fs::path&)>& edit,
        std::int64_t                                min_stale = 1)
    {
        cg::test::ScratchDir scratch{fs::path{"ccg-incr-scratch"} / name};
        const fs::path&      base = scratch.base;
        const fs::path       tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            std::format("[{}] baseline indexes full and clean", name));

        edit(tree);
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0,
            std::format("[{}] second run is incremental and clean", name));
        cg::test::check(
            r,
            second.stale >= min_stale,
            std::format(
                "[{}] re-parsed at least {} TU (stale: {})",
                name,
                min_stale,
                second.stale));

        compare_full_reference(r, base, tree, db_inc, name);
    }

    // ------------------------------------------------------------- 场景
    // --------

    void equiv_body_edit(R& r)
    {
        scenario(
            r,
            "body",
            [](const fs::path& tree)
            {
                append_file(
                    tree / "main.cpp",
                    "\nnamespace incr_body {\nint body_marker()\n{\n    "
                    "return 1;\n}\n}  // namespace incr_body\n");
            });
    }

    void equiv_shared_header(R& r)
    {
        // core/math.hpp 在每个 TU 的传递闭包里：六个全得
        // 重解析，且每个点位出现计数器必须重建到与全量
        // 索引相同的值。追加自带守卫：文件的
        // 自身 include 守卫止于最后一个 #endif，无守卫的尾巴
        // 会在一个 TU 内每次重新包含时被重复定义。
        scenario(
            r,
            "shared-header",
            [](const fs::path& tree)
            {
                append_file(
                    tree / "core" / "math.hpp",
                    "\n#ifndef SAMPLE2_INCR_HDR_MARKER\n"
                    "#define SAMPLE2_INCR_HDR_MARKER\n"
                    "namespace incr_hdr {\ninline int header_marker()\n{\n"
                    "    return 2;\n}\n}  // namespace incr_hdr\n"
                    "#endif  // SAMPLE2_INCR_HDR_MARKER\n");
            },
            6);
    }

    void equiv_add_file(R& r)
    {
        scenario(
            r,
            "add-file",
            [](const fs::path& tree)
            {
                write_file(
                    tree / "sim" / "extra.cpp",
                    "#include \"core/math.hpp\"\n\nnamespace incr_add {\nint "
                    "extra_marker()\n{\n    return core::lerp(0.0, 1.0, 0.5) "
                    "> 0.5 ? 1 : 0;\n}\n}  // namespace incr_add\n");
                const fs::path cdb = tree / "compile_commands.json";
                write_file(
                    cdb,
                    add_db_entry(
                        read_file(cdb),
                        "{\n    \"directory\": \".\",\n    "
                        "\"file\": \"sim/extra.cpp\",\n    "
                        "\"command\": \"c++ -std=c++23 -I . -I "
                        "X:/ccg-fake/toolchain/include/c++/v1 -I "
                        "X:/ccg-fake/toolchain/include -c "
                        "sim/extra.cpp -o extra.o\"\n  }"));
            });
    }

    void equiv_delete_file(R& r)
    {
        // 删源文件及其编译数据库条目：OrderBook 的类外
        // 定义消失；调用者的边悬空，必须与全量重索引
        // 丢弃它们的方式分毫不差。
        scenario(
            r,
            "delete-file",
            [](const fs::path& tree)
            {
                std::error_code ec;
                fs::remove(tree / "market" / "book.cpp", ec);
                const fs::path cdb = tree / "compile_commands.json";
                write_file(
                    cdb,
                    drop_db_entry(read_file(cdb), "market/book.cpp"));
            });
    }

    void equiv_drop_entry_keep_file(R& r)
    {
        // TU 集合变化：编译数据库条目消失但文件留在
        // 磁盘。Engine`<OrderBook>`::run 的定义符号走了；main 进它的
        // 调用边必须像全量索引一样被重新解析（丢弃），
        // 且该行绝不能借仍存在的文件幸存。
        scenario(
            r,
            "drop-entry-keep-file",
            [](const fs::path& tree)
            {
                const fs::path cdb = tree / "compile_commands.json";
                write_file(
                    cdb,
                    drop_db_entry(read_file(cdb), "sim/engine.cpp"));
            });
    }

    void equiv_rename(R& r)
    {
        scenario(
            r,
            "rename",
            [](const fs::path& tree)
            {
                std::error_code ec;
                fs::rename(
                    tree / "strategy" / "momentum.cpp",
                    tree / "strategy" / "momentum2.cpp",
                    ec);
                const fs::path cdb = tree / "compile_commands.json";
                std::string    text = read_file(cdb);
                for (std::size_t pos = 0;
                     (pos = text.find("strategy/momentum.cpp", pos))
                     != std::string::npos;
                     pos += std::string_view{"strategy/momentum2.cpp"}.size())
                {
                    text.replace(
                        pos,
                        std::string_view{"strategy/momentum.cpp"}.size(),
                        "strategy/momentum2.cpp");
                }
                write_file(cdb, text);
            });
    }

    void equiv_main_body_edge(R& r)
    {
        // TU 主文件中部的体编辑：插入点下方每个点位行
        // 都挪位且出现一条新调用边。main 必须进入重写集
        // （不只是重解析），否则其编辑前的点位行会以陈旧
        // 行号幸存而阶段 A 刷新符号——这正是纯追加
        // "body" 场景结构上看不见的分歧。
        scenario(
            r,
            "main-body-edge",
            [&](const fs::path& tree)
            {
                const fs::path    victim = tree / "market" / "order.cpp";
                const std::string anchor =
                    "    const double inner = fee(levels - 1);";
                std::string       text = read_file(victim);
                const std::size_t at = text.find(anchor);
                cg::test::check(
                    r,
                    at != std::string::npos,
                    "order.cpp fee body anchor found");
                if (at != std::string::npos)
                {
                    text.replace(
                        at,
                        anchor.size(),
                        "    const unsigned long long probe = "
                        "core::gcd(12, 18);\n"
                        "    (void)probe;\n"
                            + anchor);
                    write_file(victim, text);
                }
            });
    }

    void equiv_main_include_add(R& r)
    {
        // main 顶部新增一行 `#include`：它自己的 include 行与
        // 点位挪动，新观察到的头文件（core/vec.hpp，此前
        // 只被 main.cpp 观察）必须重建其出现计数器——
        // 这会重解析该头文件的所有观察者：stale 2。
        scenario(
            r,
            "main-include-add",
            [](const fs::path& tree)
            {
                const fs::path victim = tree / "infra" / "logger.cpp";
                write_file(
                    victim,
                    "#include \"core/vec.hpp\"\n" + read_file(victim));
            },
            2);
    }

    /// 全量参照尾（参照树允许合法失败形态）：比对后清理参照树与库。
    void compare_full_reference_dirty(
        R&               r,
        const fs::path&  base,
        const fs::path&  tree,
        const fs::path&  db_inc,
        std::string_view label)
    {
        std::error_code ec2;
        const fs::path  tree2 = base / "tree-ref";
        (void)fs::remove_all(tree2, ec2);
        copy_tree(tree, tree2);
        const fs::path db_full = base / "ref.db";
        (void)fs::remove(db_full, ec2);
        (void)index_tree(tree2, db_full);
        expect_equal(
            r,
            db_inc,
            db_full,
            label,
            cg::util::norm_path(tree.generic_string()),
            cg::util::norm_path(tree2.generic_string()));
        (void)fs::remove_all(tree2, ec2);
        (void)fs::remove(db_full, ec2);
    }

    void equiv_break_heal_edit(R& r)
    {
        // core/vec.hpp 只被 main.cpp 包含。删除它弄失败那一个
        // TU：其行被清除，它观察过的每个头文件必须失去
        // 出现加成。逐字节还原文件必须治好库
        // （失败运行清掉了 main 的 include 行——没有一次重写，
        // 孤儿清扫随之抹掉头文件整个子图，静默
        // 且永久），且对还原后头文件的编辑仍必须
        // 传播。
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "break-heal"};
        const fs::path& base = scratch.base;
        std::error_code ec;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const std::string vec_saved = read_file(tree / "core" / "vec.hpp");
        const fs::path    db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(r, first.failed == 0, "break-heal baseline is clean");

        // 破坏：头文件消失，观察它的 TU 解析失败。
        fs::remove(tree / "core" / "vec.hpp", ec);
        const cg::graph::IndexSummary broken = index_tree(tree, db_inc);
        cg::test::check(
            r,
            broken.failed == 1,
            std::format(
                "broken run fails exactly the observing TU "
                "(failed {})",
                broken.failed));
        compare_full_reference_dirty(r, base, tree, db_inc, "break");

        // 治愈：逐字节还原必须带回 vec.hpp 子图。
        write_file(tree / "core" / "vec.hpp", vec_saved);
        const cg::graph::IndexSummary healed = index_tree(tree, db_inc);
        cg::test::check(
            r,
            healed.failed == 0 && healed.stale >= 1,
            std::format(
                "healed run re-parses and succeeds (stale "
                "{}, failed {})",
                healed.stale,
                healed.failed));
        compare_full_reference_dirty(r, base, tree, db_inc, "heal");

        // 治愈后编辑：还原的头文件必须仍被跟踪。
        append_file(
            tree / "core" / "vec.hpp",
            "\nnamespace incr_heal {\ninline double vec_marker(const "
            "core::Vec3& v)\n{\n    return v.length();\n}\n}  // "
            "namespace incr_heal\n");
        const cg::graph::IndexSummary edited = index_tree(tree, db_inc);
        cg::test::check(
            r,
            edited.stale >= 1 && edited.failed == 0,
            std::format(
                "edit-after-heal re-parses the observer "
                "(stale {}, failed {})",
                edited.stale,
                edited.failed));
        compare_full_reference_dirty(r, base, tree, db_inc, "heal-edit");
    }

    // ------------------------------------------------------ 指纹套件
    // ----------

    void fp_touch_only(R& r)
    {
        cg::test::ScratchDir scratch{fs::path{"ccg-incr-scratch"} / "touch"};
        const fs::path&      base = scratch.base;
        std::error_code      ec;
        const fs::path       tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path db_file = base / "ccg.db";
        (void)index_tree(tree, db_file);

        // 内容不变只触碰每个文件的 mtime：sha256 确认
        // 必须保持每个 TU 跳过（一次 checkout 不得重解析语料）。
        const auto later =
            fs::file_time_type::clock::now() + std::chrono::hours{1};
        for (const fs::directory_entry& e :
             fs::recursive_directory_iterator(tree, ec))
        {
            if (e.is_regular_file(ec))
            {
                fs::last_write_time(e.path(), later, ec);
            }
        }
        const cg::graph::IndexSummary sum = index_tree(tree, db_file);
        cg::test::check(
            r,
            sum.mode == "incremental",
            "touch run is incremental");
        cg::test::check(
            r,
            sum.skipped == 6 && sum.stale == 0 && sum.fresh == 0,
            std::format(
                "mtime-only touch skips everything (skipped "
                "{}, stale {}, fresh {})",
                sum.skipped,
                sum.stale,
                sum.fresh));
        // 没有任何行变化。
        db::GraphStore store{db_file.string()};
        cg::test::check(
            r,
            db::stats(store).symbols == sum.symbols,
            "touch run leaves the graph untouched");
    }

    void fp_paranoid_mtime_preserving(R& r)
    {
        cg::test::ScratchDir scratch{fs::path{"ccg-incr-scratch"} / "paranoid"};
        const fs::path&      base = scratch.base;
        const fs::path       tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path db_file = base / "ccg.db";
        (void)index_tree(tree, db_file);

        // 等长内容变异且 mtime 还原：stat 快路径
        // 看不见；--paranoid 的全量哈希扫描必须看见。
        mtime_blind_edit(
            r,
            tree / "main.cpp",
            "cross-file call chain",
            "victim");

        const cg::graph::IndexSummary blind = index_tree(tree, db_file);
        cg::test::check(
            r,
            blind.stale == 0,
            "normal run cannot see an mtime-preserving edit "
            "(documented; --paranoid closes it)");
        const cg::graph::IndexSummary aware =
            index_tree(tree, db_file, {.paranoid = true});
        cg::test::check(
            r,
            aware.stale >= 1,
            "--paranoid re-parses the mtime-preserving edit");

        compare_full_reference(r, base, tree, db_file, "paranoid");
    }

    void fp_command_digest(R& r)
    {
        cg::test::ScratchDir scratch{fs::path{"ccg-incr-scratch"} / "digest"};
        const fs::path&      base = scratch.base;
        const fs::path       tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path db_file = base / "ccg.db";
        (void)index_tree(tree, db_file);

        // 同文件、不同旗标：按条目的命令摘要把每个 TU
        // 标为 stale，哪怕每个内容哈希都命中（Release 库盖
        // Debug 库的盲区）。
        const fs::path    cdb = tree / "compile_commands.json";
        std::string       text = read_file(cdb);
        const std::string from = " -std=c++23 ";
        const std::string to = " -std=c++23 -DINCR_DIGEST_PROBE ";
        for (std::size_t pos = 0;
             (pos = text.find(from, pos)) != std::string::npos;
             pos += to.size())
        {
            text.replace(pos, from.size(), to);
        }
        write_file(cdb, text);
        const cg::graph::IndexSummary sum = index_tree(tree, db_file);
        cg::test::check(
            r,
            sum.stale == 6 && sum.skipped == 0,
            std::format(
                "command-digest change re-parses all TUs "
                "(stale {}, skipped {})",
                sum.stale,
                sum.skipped));

        compare_full_reference(r, base, tree, db_file, "digest");
    }

    void fp_duplicate_tu_dedup(R& r)
    {
        // 完全相同的重复条目（同主文件、同命令）共享
        // 第一次解析：出现计数器不得翻倍。
        cg::test::ScratchDir scratch{fs::path{"ccg-incr-scratch"} / "dedup"};
        const fs::path&      base = scratch.base;
        const fs::path       tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);

        const fs::path    cdb = tree / "compile_commands.json";
        const std::string text = read_file(cdb);
        const std::size_t hit = text.find("main.cpp");
        const std::size_t entry_begin = text.rfind('{', hit);
        const std::size_t entry_end = text.find('}', hit);
        const std::string entry =
            text.substr(entry_begin, entry_end - entry_begin + 1);
        write_file(cdb, add_db_entry(text, entry));

        const fs::path                db7 = base / "seven.db";
        const cg::graph::IndexSummary sum = index_tree(tree, db7);
        cg::test::check(
            r,
            sum.tus == 7 && sum.failed == 0,
            "duplicate entry indexes as 7 TUs");
        // 重复条目共享首条目的单次解析：计数器必须
        // 匹配去重后的作业数（6）而非原始条目数（7）。
        cg::test::check(
            r,
            sum.fresh + sum.stale + sum.skipped + sum.failed == 6,
            std::format(
                "statistics count deduped jobs (fresh {}, "
                "stale {}, skipped {}, failed {})",
                sum.fresh,
                sum.stale,
                sum.skipped,
                sum.failed));

        const fs::path tree2 = base / "tree-full";
        copy_tree(tree, tree2);
        write_file(
            tree2 / "compile_commands.json",
            read_file(
                fs::path{std::string_view{fixture_dir}}
                / "compile_commands.json"));
        const fs::path db6 = base / "six.db";
        (void)index_tree(tree2, db6);
        expect_equal(
            r,
            db7,
            db6,
            "dedup",
            cg::util::norm_path(tree.generic_string()),
            cg::util::norm_path(tree2.generic_string()));
    }

    // 同一主文件在两条不同命令下（单库混配置）：
    // 指纹以（file, digest）为键，两条条目各保
    // 各自的新鲜度，第二次运行全跳过——单一摘要槽
    // 会让它们永远翻来覆去变 stale（在活的参考语料库上发现，
    // 该库有 45 个这样的文件）。
    void fp_divergent_duplicate_tus(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "divergent"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);

        // 复制 main.cpp 条目并多加一个旗标。
        const fs::path    cdb = tree / "compile_commands.json";
        const std::string text = read_file(cdb);
        const std::size_t hit = text.find("main.cpp");
        const std::size_t entry_begin = text.rfind('{', hit);
        const std::size_t entry_end = text.find('}', hit);
        std::string       flagged =
            text.substr(entry_begin, entry_end - entry_begin + 1);
        const std::size_t flag_at = flagged.find("-std=c++23");
        if (flag_at != std::string::npos)
        {
            flagged.replace(
                flag_at,
                std::string_view{"-std=c++23"}.size(),
                "-std=c++23 -DINCR_B");
        }
        write_file(cdb, add_db_entry(text, flagged));

        const fs::path                db_file = base / "ccg.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_file);
        cg::test::check(
            r,
            first.tus == 7 && first.failed == 0,
            "divergent duplicate indexes as 7 TUs");
        const cg::graph::IndexSummary second = index_tree(tree, db_file);
        cg::test::check(
            r,
            second.skipped == 7 && second.stale == 0,
            std::format(
                "divergent duplicates both stay fresh "
                "(skipped {}, stale {})",
                second.skipped,
                second.stale));
    }

    void fp_dry_run_writes_nothing(R& r)
    {
        cg::test::ScratchDir scratch{fs::path{"ccg-incr-scratch"} / "dryrun"};
        const fs::path&      base = scratch.base;
        const fs::path       tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path db_file = base / "ccg.db";
        (void)index_tree(tree, db_file);

        const std::vector<std::string> before = [&]
        {
            db::GraphStore store{db_file.string()};
            return db::dump_symbols(store);
        }();

        append_file(tree / "main.cpp", "\n// dry-run marker\n");
        const cg::graph::IndexSummary plan =
            index_tree(tree, db_file, {.dry_run = true});
        cg::test::check(
            r,
            plan.dry_run && plan.stale >= 1,
            "dry run plans the edit without executing it");

        const std::vector<std::string> after = [&]
        {
            db::GraphStore store{db_file.string()};
            return db::dump_symbols(store);
        }();
        cg::test::check(r, before == after, "dry run wrote nothing");

        const cg::graph::IndexSummary real = index_tree(tree, db_file);
        cg::test::check(
            r,
            real.stale == 1 && !real.dry_run,
            "real run afterwards re-parses exactly the edited TU");
    }

    /// 干跑计划与真实运行的计数面一致性断言。
    void expect_dry_plan_matches(
        R&                             r,
        std::string_view               label,
        const cg::graph::IndexSummary& plan,
        const cg::graph::IndexSummary& real)
    {
        cg::test::check(
            r,
            plan.dry_run && plan.stale == real.stale && plan.fresh == real.fresh
                && plan.skipped == real.skipped,
            std::format(
                "[{}] dry plan == real run (dry {}/{}/{}, "
                "real {}/{}/{})",
                label,
                plan.stale,
                plan.fresh,
                plan.skipped,
                real.stale,
                real.fresh,
                real.skipped));
    }

    void fp_dry_run_plan_matches(R& r)
    {
        // CLI 契约：--dry-run 计划从不解析，所以其闭包
        // 扩张骑着已记录的 include 图外加被删条目
        // 种子——对被删条目是精确的（删无需解析
        // 就可见），对全新 TU 是下界（其新 include
        // 拉进的观察者只在真实运行解析它时才浮出）。
        cg::test::ScratchDir scratch{fs::path{"ccg-incr-scratch"} / "dryplan"};
        const fs::path&      base = scratch.base;
        const fs::path       tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path db_file = base / "ccg.db";
        (void)index_tree(tree, db_file);

        // TU 集合变化 1：删 sim/engine.cpp 条目，保留文件。
        const fs::path cdb = tree / "compile_commands.json";
        write_file(cdb, drop_db_entry(read_file(cdb), "sim/engine.cpp"));
        const cg::graph::IndexSummary drop_plan =
            index_tree(tree, db_file, {.dry_run = true});
        const cg::graph::IndexSummary drop_real = index_tree(tree, db_file);
        expect_dry_plan_matches(r, "drop-entry", drop_plan, drop_real);
        cg::test::check(
            r,
            drop_real.stale >= 2,
            "dropping an entry re-parses the remaining observers");

        // TU 集合变化 2：全新 TU 包含一个已被跟踪的头文件。
        write_file(
            tree / "sim" / "extra.cpp",
            "#include \"core/math.hpp\"\n\nnamespace incr_plan {\nint "
            "extra_marker()\n{\n    return core::lerp(0.0, 1.0, 0.5) > "
            "0.5 ? 1 : 0;\n}\n}  // namespace incr_plan\n");
        write_file(
            cdb,
            add_db_entry(
                read_file(cdb),
                "{\n    \"directory\": \".\",\n    "
                "\"file\": \"sim/extra.cpp\",\n    "
                "\"command\": \"c++ -std=c++23 -I . -I "
                "X:/ccg-fake/toolchain/include/c++/v1 -I "
                "X:/ccg-fake/toolchain/include -c "
                "sim/extra.cpp -o extra.o\"\n  }"));
        const cg::graph::IndexSummary add_plan =
            index_tree(tree, db_file, {.dry_run = true});
        const cg::graph::IndexSummary add_real = index_tree(tree, db_file);
        cg::test::check(
            r,
            add_plan.dry_run && add_plan.fresh == 1 && add_plan.stale >= 0
                && add_plan.fresh + add_plan.stale
                       <= add_real.fresh + add_real.stale,
            std::format(
                "[add-tu] dry plan is a lower bound of the real run "
                "(dry {}/{}/{}, real {}/{}/{})",
                add_plan.stale,
                add_plan.fresh,
                add_plan.skipped,
                add_real.stale,
                add_real.fresh,
                add_real.skipped));
        cg::test::check(
            r,
            add_real.fresh == 1 && add_real.stale >= 1,
            "a new TU is fresh work plus observer re-parses");
    }

    // ------------------------------------------------- 缺陷修复回归 ----------

    // ASCII 大小写折叠辅助（测试本地）：索引器的文件身份折叠。
    [[nodiscard]]
    auto fold_ascii(std::string s) -> std::string
    {
        std::ranges::transform(
            s,
            s.begin(),
            [](char c)
            {
                return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a')
                                            : c;
            });
        return s;
    }

    // 一张 files 表绝不能同时持有互相折叠的两行：在
    // 大小写不敏感文件系统上它们是同一个文件，第二行会
    // 拖着一个重复的整子图。
    [[nodiscard]]
    auto folded_duplicate_count(const fs::path& db_file) -> int
    {
        db::GraphStore        store{db_file.string()};
        std::set<std::string> seen;
        int                   dups = 0;
        for (const db::FileRow& fr : db::all_files(store))
        {
            if (!seen.insert(fold_ascii(fr.path)).second)
            {
                ++dups;
            }
        }
        return dups;
    }

    // 大小写漂移（实测语料）：重拼成不同
    // 大小写的编译数据库（外加匹配的根拼写）必须复用
    // 已索引的行并收敛到重拼后树的全新全量状态，
    // 而不是复制每个头文件子图。翻回去必须
    // 再次收敛，而手工植入的折叠重复行（修复前
    // 运行留下的形态）必须被普通运行治愈。
    void equiv_case_drift(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "case-drift"};
        const fs::path& base = scratch.base;
        std::error_code ec;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "case-drift baseline indexes full and clean");
        std::int64_t want_files = 0;
        {
            db::GraphStore store{db_inc.string()};
            want_files = db::stats(store).files;
        }

        // 重拼树路径：同一物理目录、末段大写。
        // 只在大小写不敏感文件系统上可寻址。
        std::string       respelled = tree.generic_string();
        const std::size_t last = respelled.find_last_of('/');
        for (std::size_t i = last + 1; i < respelled.size(); ++i)
        {
            respelled[i] = static_cast<char>(
                std::toupper(static_cast<unsigned char>(respelled[i])));
        }
        const fs::path tree_ci{respelled};
        if (!fs::equivalent(tree, tree_ci, ec))
        {
            cg::test::check(
                r,
                true,
                "case-drift needs a case-insensitive filesystem; "
                "skipped on this platform");
            return;
        }
        ec.clear();

        const cg::graph::IndexSummary second = index_tree(tree_ci, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0
                && second.stale == first.tus,
            std::format(
                "case drift re-parses every TU in an "
                "incremental run (mode {}, stale {}, "
                "failed {})",
                second.mode,
                second.stale,
                second.failed));
        {
            db::GraphStore                 store{db_inc.string()};
            const std::vector<db::FileRow> rows = db::all_files(store);
            const std::string prefix = cg::util::norm_path(respelled) + "/";
            bool              stale_spelling = false;
            for (const db::FileRow& fr : rows)
            {
                if (!fr.path.starts_with(prefix))
                {
                    stale_spelling = true;
                }
            }
            cg::test::check(
                r,
                !stale_spelling && std::cmp_equal(rows.size(), want_files)
                    && folded_duplicate_count(db_inc) == 0,
                std::format(
                    "drifted rows are re-spelled in place "
                    "(files {}, want {}, folded dups {}, "
                    "stale spellings {})",
                    rows.size(),
                    want_files,
                    folded_duplicate_count(db_inc),
                    stale_spelling));
        }

        // 漂移拼写下的全新全量参照。
        const fs::path tree_full = base / "TREEFULL";
        copy_tree(tree, tree_full);
        const fs::path db_full = base / "full.db";
        (void)index_tree(tree_full, db_full);
        expect_equal(
            r,
            db_inc,
            db_full,
            "case-drift",
            cg::util::norm_path(tree_ci.generic_string()),
            cg::util::norm_path(tree_full.generic_string()));

        // 翻回原始拼写：再次收敛，随后零增量
        // 运行必须全跳过（无翻来覆去的重复行）。
        const cg::graph::IndexSummary back = index_tree(tree, db_inc);
        cg::test::check(
            r,
            back.failed == 0 && back.stale == first.tus,
            std::format(
                "case flip-back re-parses every TU (stale "
                "{}, failed {})",
                back.stale,
                back.failed));
        const cg::graph::IndexSummary settled = index_tree(tree, db_inc);
        cg::test::check(
            r,
            settled.skipped == first.tus && settled.stale == 0
                && folded_duplicate_count(db_inc) == 0,
            std::format(
                "post-drift zero-delta skips all (skipped "
                "{}, stale {})",
                settled.skipped,
                settled.stale));

        // 修复前损伤形态：手工植入的折叠重复行（已索引
        // 头文件的第二拼写）必须被普通运行治愈。
        {
            db::GraphStore store{db_inc.string()};
            std::string    victim;
            for (const db::FileRow& fr : db::all_files(store))
            {
                if (fr.path.ends_with("core/math.hpp"))
                {
                    victim = fr.path;
                    break;
                }
            }
            cg::test::check(r, !victim.empty(), "found core/math.hpp row");
            if (!victim.empty())
            {
                const std::size_t slash = victim.find_last_of('/');
                victim[slash + 1] = 'M'; // core/Math.hpp: same file, new case
                (void)store.upsert_file(victim);
            }
            cg::test::check(
                r,
                folded_duplicate_count(db_inc) == 1,
                "planted duplicate row is in place");
        }
        const cg::graph::IndexSummary healed = index_tree(tree, db_inc);
        cg::test::check(
            r,
            healed.failed == 0 && folded_duplicate_count(db_inc) == 0,
            std::format(
                "planted folded duplicate healed (failed "
                "{}, dups {})",
                healed.failed,
                folded_duplicate_count(db_inc)));
    }

    // 退役命令摘要：指纹表必须
    // 恰好持有当前摘要——每条活编译数据库条目每 main
    // 一行、非 main 一行 ''——绝不是文件被编译过的
    // 每条命令的历史。命令翻两次；每次运行后每个文件恰好
    // 拥有一行指纹（修复前运行把退役的
    // 永远留着，连 --full 都洗不掉）。
    /// 指纹表每文件恰一行（退役条目的旧摘要已删）断言。
    void expect_one_fp_row_per_file(
        R&               r,
        const fs::path&  db_file,
        std::string_view label)
    {
        db::GraphStore            store{db_file.string()};
        std::int64_t              rows = 0;
        bool                      multi = false;
        std::map<db::FileId, int> per_file;
        for (const db::FingerprintRow& fp : db::all_fingerprints(store))
        {
            ++rows;
            if (++per_file[fp.file_id] > 1)
            {
                multi = true;
            }
        }
        const std::int64_t files = db::stats(store).files;
        cg::test::check(
            r,
            !multi && rows == files,
            std::format(
                "[{}] fingerprints hold only current "
                "digests (files {}, rows {}, any file "
                "with several rows: {})",
                label,
                files,
                rows,
                multi));
    }

    void fp_retired_digest_pruned(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "retired-digest"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path db_file = base / "ccg.db";
        (void)index_tree(tree, db_file);

        const fs::path    cdb = tree / "compile_commands.json";
        const std::string original = read_file(cdb);
        const std::string from = " -std=c++23 ";
        const std::string to = " -std=c++23 -DINCR_RETIRE_PROBE ";
        std::string       flagged = original;
        for (std::size_t pos = 0;
             (pos = flagged.find(from, pos)) != std::string::npos;
             pos += to.size())
        {
            flagged.replace(pos, from.size(), to);
        }

        write_file(cdb, flagged);
        const cg::graph::IndexSummary flip1 = index_tree(tree, db_file);
        cg::test::check(r, flip1.stale == 6, "digest flip re-parses all TUs");
        expect_one_fp_row_per_file(r, db_file, "digest-flip");

        write_file(cdb, original);
        const cg::graph::IndexSummary flip2 = index_tree(tree, db_file);
        cg::test::check(
            r,
            flip2.stale == 6,
            "digest flip-back re-parses all TUs");
        expect_one_fp_row_per_file(r, db_file, "digest-flip-back");
    }

    // 失败 TU 上的陈旧内容哈希：重解析
    // 且失败的脏 TU 仍必须记录解析所针对
    // 内容的哈希——同一树的全新全量运行记录的
    // 正是那些字节。一步弄坏观察头文件并编辑 main。
    void fp_failed_tu_content_hash(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "failed-hash"};
        const fs::path& base = scratch.base;
        std::error_code ec;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const std::string vec_saved = read_file(tree / "core" / "vec.hpp");
        const fs::path    db_file = base / "ccg.db";
        (void)index_tree(tree, db_file);

        append_file(tree / "main.cpp", "\n// failed-hash marker\n");
        fs::remove(tree / "core" / "vec.hpp", ec);
        const cg::graph::IndexSummary broken = index_tree(tree, db_file);
        cg::test::check(
            r,
            broken.failed == 1,
            std::format(
                "broken run fails exactly the observing TU "
                "(failed {})",
                broken.failed));
        {
            db::GraphStore store{db_file.string()};
            const auto     row = store.find_file(
                cg::util::norm_path((tree / "main.cpp").generic_string()));
            cg::test::check(
                r,
                row.has_value() && row->status == cg::util::ParseStatus::Failed,
                "failed main is marked Failed");
            cg::test::check(
                r,
                row.has_value()
                    && row->content_hash.value_or("")
                           == cg::util::sha256_file_hex(
                               (tree / "main.cpp").string()),
                "failed TU records the attempted content hash");
        }

        // 治愈并收敛：还原头文件的子图回来，
        // 整个库等于全新全量索引（含哈希）。
        write_file(tree / "core" / "vec.hpp", vec_saved);
        const cg::graph::IndexSummary healed = index_tree(tree, db_file);
        cg::test::check(
            r,
            healed.failed == 0 && healed.stale >= 1,
            std::format(
                "healed run re-parses and succeeds (stale "
                "{}, failed {})",
                healed.stale,
                healed.failed));
        // 参照树仍含被删 TU（合法失败），不走 compare_full_reference 的
        // 干净参照前提，保留显式尾。
        {
            const fs::path tree2 = base / "tree-full";
            copy_tree(tree, tree2);
            const fs::path db_full = base / "full.db";
            (void)index_tree(tree2, db_full);
            expect_equal(
                r,
                db_file,
                db_full,
                "failed-hash-heal",
                cg::util::norm_path(tree.generic_string()),
                cg::util::norm_path(tree2.generic_string()));
        }
    }

    // 干跑字节估计：计划的 ~bytes 只能统计
    // 真会重解析的 TU。全跳过计划曾报整棵
    // 树的大小（"0 of 6 TUs to re-parse (~12 KB)"）。
    void fp_dry_run_dirty_bytes(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "dry-bytes"};
        const fs::path& base = scratch.base;
        std::error_code ec;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path db_file = base / "ccg.db";
        (void)index_tree(tree, db_file);

        const cg::graph::IndexSummary noop =
            index_tree(tree, db_file, {.dry_run = true});
        cg::test::check(
            r,
            noop.stale == 0 && noop.fresh == 0 && noop.dirty_bytes == 0,
            std::format(
                "no-op dry run plans zero TUs and zero bytes "
                "(stale {}, bytes {})",
                noop.stale,
                noop.dirty_bytes));

        append_file(tree / "main.cpp", "\n// dry-run bytes marker\n");
        const cg::graph::IndexSummary plan =
            index_tree(tree, db_file, {.dry_run = true});
        const auto size = fs::file_size(tree / "main.cpp", ec);
        cg::test::check(
            r,
            plan.stale == 1 && !ec && std::cmp_equal(plan.dirty_bytes, size),
            std::format(
                "edited dry run counts exactly the edited "
                "main's bytes (stale {}, bytes {}, file {})",
                plan.stale,
                plan.dirty_bytes,
                ec ? -1 : static_cast<std::int64_t>(size)));
    }

    // 缺失的从未索引 main：文件在磁盘上不存在
    // 的编译数据库条目必须让其 files 行保持 Failed——与早已
    // 把它计入的摘要一致——且后续运行保持 Failed。修复前
    // 的 Ok 循环把新建的行翻回 parse_status Ok / error 0。
    /// 幽灵条目行保持 Failed 且其余文件全部 Ok 的断言。
    void expect_ghost_entry_failed(
        R&               r,
        const fs::path&  db_file,
        const fs::path&  tree,
        std::string_view label)
    {
        db::GraphStore store{db_file.string()};
        const auto     ghost = store.find_file(
            cg::util::norm_path((tree / "sim" / "ghost.cpp").generic_string()));
        bool others_ok = true;
        for (const db::FileRow& fr : db::all_files(store))
        {
            if (fr.status != cg::util::ParseStatus::Ok
                && fr.path
                       != cg::util::norm_path(
                           (tree / "sim" / "ghost.cpp").generic_string()))
            {
                others_ok = false;
            }
        }
        cg::test::check(
            r,
            ghost.has_value() && ghost->status == cg::util::ParseStatus::Failed
                && ghost->error_count == 1 && others_ok,
            std::format(
                "[{}] missing entry row stays Failed, "
                "everything else Ok",
                label));
    }

    void fp_missing_entry_status(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "missing-entry"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        // 把 sim/engine.cpp 换成磁盘上无文件的幽灵条目。
        const fs::path cdb = tree / "compile_commands.json";
        write_file(
            cdb,
            add_db_entry(
                drop_db_entry(read_file(cdb), "sim/engine.cpp"),
                "{\n    \"directory\": \".\",\n    \"file\": "
                "\"sim/ghost.cpp\",\n    \"command\": \"c++ "
                "-std=c++23 -I . -I "
                "X:/ccg-fake/toolchain/include/c++/v1 -I "
                "X:/ccg-fake/toolchain/include -c sim/ghost.cpp -o "
                "ghost.o\"\n  }"));
        const fs::path                db_file = base / "ccg.db";
        const cg::graph::IndexSummary sum = index_tree(tree, db_file);
        cg::test::check(
            r,
            sum.failed == 1,
            std::format(
                "run reports the missing entry (failed {})",
                sum.failed));

        expect_ghost_entry_failed(r, db_file, tree, "first run");
        const cg::graph::IndexSummary again = index_tree(tree, db_file);
        cg::test::check(
            r,
            again.failed == 1,
            "second run still reports the missing entry");
        expect_ghost_entry_failed(r, db_file, tree, "second run");

        // 参照树仍含幽灵 TU（合法失败），保留显式尾（同上）。
        {
            const fs::path tree2 = base / "tree-full";
            copy_tree(tree, tree2);
            const fs::path db_full = base / "full.db";
            (void)index_tree(tree2, db_full);
            expect_equal(
                r,
                db_file,
                db_full,
                "missing-entry",
                cg::util::norm_path(tree.generic_string()),
                cg::util::norm_path(tree2.generic_string()));
        }
    }

    // 清除与存活类同名的死类（实测语料）：夹具的死 StaleStrategy
    // 与 MomentumStrategy 在 blend/decay/base_name 上相撞。调用边只
    // 认精确匹配，模板体的依赖调用点只认实例体里采集到的精确证据，
    // 裸名的候选从多个剩到一个不改变任何调用边的解析结果。移除死
    // 类后增量库必须与全量重建行行相同，不因清除留下差额。
    constexpr std::string_view stale_class_decl =
        "// DEAD CLASS: an abandoned mean-reversion experiment; nothing "
        "instantiates\n// it and nothing calls its methods.\nclass "
        "StaleStrategy : public StrategyBase<StaleStrategy> {\npublic:\n"
        "    explicit StaleStrategy(int window);\n\n    void "
        "on_tick(core::Price px) override;\n\n    core::Price "
        "blend(core::Price raw, core::Price decay) const;\n    "
        "core::Price decay() const;\n    std::string base_name() "
        "const;\n};\n\n";
    constexpr std::string_view stale_class_defs =
        "    StaleStrategy::StaleStrategy(int window)\n        : "
        "StrategyBase<StaleStrategy>(window)\n    {\n    }\n\n    void "
        "StaleStrategy::on_tick(core::Price px)\n    {\n        // DEAD "
        "CODE: never runs.\n        (void)px;\n    }\n\n    core::Price "
        "StaleStrategy::blend(core::Price raw, core::Price decay) "
        "const\n    {\n        return raw * decay;\n    }\n\n    "
        "core::Price StaleStrategy::decay() const { return 0.5; }\n\n"
        "    std::string StaleStrategy::base_name() const { return "
        "\"stale\"; }\n\n";

    /// 删除文件中首个锚点块（锚点缺失时记一条失败断言）。
    void cut_anchor_block(R& r, const fs::path& p, std::string_view block)
    {
        std::string text = read_file(p);
        cg::test::check(
            r,
            text.find(block) != std::string::npos,
            "dead-class anchor block found");
        if (text.find(block) != std::string::npos)
        {
            write_file(p, text.replace(text.find(block), block.size(), ""));
        }
    }

    /// 文本内锚点替换（锚点缺失时记一条失败断言）。
    void replace_anchor(
        R&               r,
        std::string_view anchor_label,
        std::string&     text,
        std::string_view needle,
        std::string_view with)
    {
        const std::size_t at = text.find(needle);
        cg::test::check(r, at != std::string::npos, anchor_label);
        if (at != std::string::npos)
        {
            text.replace(at, needle.size(), with);
        }
    }

    void equiv_dead_same_name_class_removed(R& r)
    {
        scenario(
            r,
            "dead-class-removed",
            [&](const fs::path& tree)
            {
                cut_anchor_block(
                    r,
                    tree / "strategy" / "momentum.hpp",
                    stale_class_decl);
                cut_anchor_block(
                    r,
                    tree / "strategy" / "momentum.cpp",
                    stale_class_defs);
            },
            1);
    }

    // ================= 贡献记账制（schema v18）的行为钉子 =================
    //
    // 语料（write_vote_corpus）：CRTP 模板 Base 定义在 box.hpp（模板定义
    // 文件，常年不在编辑面——实例行 Base<Dead> 挂它）；Dead 定义在
    // dead.hpp；holder.hpp 定义 Holder : Base<Dead>（基类子句发射实例行，
    // 注册点=user.cpp）；user.cpp 包含并使用 Holder；shallow.cpp 只有
    // Dead 的前置声明 + 指针使用（浅引用——uses 边的延迟解析命中，一
    // 票）；other.cpp 用 Base<Other> 保持 box.hpp 可达。compile_commands
    // 默认给 user.cpp 两条目（-DVIEW_ONE / -DVIEW_TWO）：双编译条目天然
    // 两票，是“一票一条目”断言的载体。

    void write_vote_corpus(
        const fs::path& tree,
        bool            dual_entry,
        bool            use_holder,
        bool            with_shallow)
    {
        write_file(
            tree / "box.hpp",
            "#pragma once\n"
            "template <class D> struct Base\n"
            "{\n"
            "    const char* tag() const { return \"base\"; }\n"
            "};\n");
        write_file(
            tree / "dead.hpp",
            "#pragma once\n"
            "struct Dead\n"
            "{\n"
            "    int x;\n"
            "};\n");
        write_file(
            tree / "holder.hpp",
            "#pragma once\n"
            "#include \"box.hpp\"\n"
            "#include \"dead.hpp\"\n"
            "struct Holder : Base<Dead>\n"
            "{\n"
            "};\n");
        write_file(
            tree / "user.cpp",
            use_holder ? "#include \"holder.hpp\"\n"
                         "Holder g_holder;\n"
                         "int use_holder() { return g_holder.tag()[0]; }\n"
                       : "int use_holder() { return 0; }\n");
        if (with_shallow)
        {
            write_file(
                tree / "shallow.cpp",
                "// 浅引用：前置声明 + 指针使用，不实例化。\n"
                "// （函数必须带定义体——uses 边的 src 是外围函数符号，\n"
                "// 纯声明不发射符号也不发射名字证据。）\n"
                "struct Dead;\n"
                "Dead* observe(int seed)\n"
                "{\n"
                "    (void)seed;\n"
                "    return nullptr;\n"
                "}\n"
                "void take(Dead* p) { (void)p; }\n");
        }
        write_file(
            tree / "other.cpp",
            "#include \"box.hpp\"\n"
            "struct Other : Base<Other>\n"
            "{\n"
            "};\n"
            "Other g_other;\n");
        write_file(tree / "main.cpp", "int main() { return 0; }\n");
        std::string cdb = "[\n";
        if (dual_entry)
        {
            cdb += "  {\"directory\": \".\", \"file\": \"user.cpp\", "
                   "\"command\": \"c++ -std=c++23 -I . -DVIEW_ONE -c "
                   "user.cpp -o user1.o\"},\n";
            cdb += "  {\"directory\": \".\", \"file\": \"user.cpp\", "
                   "\"command\": \"c++ -std=c++23 -I . -DVIEW_TWO -c "
                   "user.cpp -o user2.o\"},\n";
        }
        else
        {
            cdb += "  {\"directory\": \".\", \"file\": \"user.cpp\", "
                   "\"command\": \"c++ -std=c++23 -I . -DVIEW_ONE -c "
                   "user.cpp -o user1.o\"},\n";
        }
        if (with_shallow)
        {
            cdb += "  {\"directory\": \".\", \"file\": \"shallow.cpp\", "
                   "\"command\": \"c++ -std=c++23 -I . -c shallow.cpp -o "
                   "shallow.o\"},\n";
        }
        cdb += "  {\"directory\": \".\", \"file\": \"other.cpp\", "
               "\"command\": \"c++ -std=c++23 -I . -c other.cpp -o "
               "other.o\"},\n";
        cdb += "  {\"directory\": \".\", \"file\": \"main.cpp\", "
               "\"command\": \"c++ -std=c++23 -I . -c main.cpp -o "
               "main.o\"}\n]";
        write_file(tree / "compile_commands.json", cdb);
    }

    /**
     * @brief 库内全部符号键清单，树根路径替换成 "<tree>" 占位（剥树根
     *        走现成的 strip_tree）。
     *
     * @internal 符号键内嵌所属树根，而临时目录每次运行位置不同——剥成
     *           占位后，键上的断言才与树的位置无关。
     */
    [[nodiscard]]
    auto stripped_symbol_keys(const fs::path& db_file, const fs::path& tree)
        -> std::vector<std::string>
    {
        db::GraphStore    store{db_file.string()};
        const std::string strip = cg::util::norm_path(tree.generic_string());

        std::vector<std::string> keys;
        for (const db::FullSymbolRow& s : db::all_symbol_rows(store))
        {
            keys.push_back(strip_tree(s.unique_key, strip));
        }
        return keys;
    }

    /** @brief 树内是否有以 `name_part` 开头的符号键（树根已剥）。 */
    [[nodiscard]]
    auto vote_corpus_has_symbol(
        const fs::path&  db_file,
        const fs::path&  tree,
        std::string_view name_part) -> bool
    {
        for (const std::string& key : stripped_symbol_keys(db_file, tree))
        {
            if (key.starts_with(name_part))
            {
                return true;
            }
        }
        return false;
    }

    /** @brief 库内不存在“零票行”（贡献表与符号表的一致性不变量）。 */
    void check_no_zero_vote_rows(R& r, const fs::path& db_file)
    {
        db::GraphStore         store{db_file.string()};
        std::vector<db::SymId> all;
        for (const db::FullSymbolRow& s : db::all_symbol_rows(store))
        {
            all.push_back(s.id);
        }
        const auto zeroed = store.zero_contribution_symbols(all);
        cg::test::check(
            r,
            zeroed.empty(),
            std::format(
                "no symbol row exists without at least one vote ({} "
                "zero-vote rows)",
                zeroed.size()));
    }

    /**
     * @brief 剥树根后以 `prefix` 开头的符号键条数。
     *
     * @internal 同一声明按语言拼写分裂出的多条记录共享键前缀、只差签
     *           名哈希后缀——按前缀计数，断言不必写死哈希常量，也不必
     *           辨认哪条记录是哪种拼写；键清单走现成的
     *           stripped_symbol_keys，剥树根的口径全文件一致。
     */
    [[nodiscard]]
    auto count_symbols_with_key_prefix(
        const fs::path&  db_file,
        const fs::path&  tree,
        std::string_view prefix) -> std::size_t
    {
        std::size_t n = 0;
        for (const std::string& key : stripped_symbol_keys(db_file, tree))
        {
            if (key.starts_with(prefix))
            {
                n += 1;
            }
        }
        return n;
    }

    /**
     * @brief 以 `prefix` 开头的各符号的票数表（剥后键 → 票数）。
     *
     * @internal 票数从条目侧数：逐条指纹条目问它给哪些符号投了票，
     *           同一符号被几条投中就是几票，与索引器判死所问的是同一
     *           张票表、断言的口径就是判死的口径；两条量尺各走各的查
     *           询方向，量尺错了不会与被测的判定错成同一个样子。剥树
     *           根走现成的 strip_tree。
     */
    [[nodiscard]]
    auto vote_counts_by_key(
        const fs::path&  db_file,
        const fs::path&  tree,
        std::string_view prefix) -> std::map<std::string, std::size_t>
    {
        db::GraphStore    store{db_file.string()};
        const std::string strip = cg::util::norm_path(tree.generic_string());
        std::map<db::SymId, std::size_t> votes;
        for (const db::FingerprintRow& fp : db::all_fingerprints(store))
        {
            if (fp.cmd_digest.empty())
            {
                continue; // 无命令摘要的行不是编译条目，从不投票
            }
            for (const db::SymId id :
                 store.contributions_of_entry(fp.file_id, fp.cmd_digest))
            {
                votes[id] += 1;
            }
        }
        std::map<std::string, std::size_t> out;
        for (const db::FullSymbolRow& s : db::all_symbol_rows(store))
        {
            const std::string key = strip_tree(s.unique_key, strip);
            if (key.starts_with(prefix))
            {
                const auto it = votes.find(s.id);
                out.emplace(key, it == votes.end() ? 0 : it->second);
            }
        }
        return out;
    }

    /**
     * @brief 以 `prefix` 开头的全部符号的 calls 边目标键集（并集，剥树
     *        根，升序去重）。
     *
     * @internal 一遍全表扫描同时建编号到剥后键的映射（剥树根走现成的
     *           strip_tree），前缀筛选直接在这份映射上做，不再二次开
     *           库；目标按剥后键比对——边的目标编号在两个库里分配不
     *           同，键才是跨库稳定的身份。
     */
    [[nodiscard]]
    auto calls_target_keys(
        const fs::path&  db_file,
        const fs::path&  tree,
        std::string_view src_prefix) -> std::vector<std::string>
    {
        db::GraphStore    store{db_file.string()};
        const std::string strip = cg::util::norm_path(tree.generic_string());
        std::map<db::SymId, std::string> key_of;
        for (const db::FullSymbolRow& s : db::all_symbol_rows(store))
        {
            key_of.emplace(s.id, strip_tree(s.unique_key, strip));
        }
        std::vector<std::string> out;
        for (const auto& [id, key] : key_of)
        {
            if (!key.starts_with(src_prefix))
            {
                continue;
            }
            for (const db::EdgeRow& e :
                 store.edges_of_raw(id, true, db::EdgeType::Calls))
            {
                out.push_back(key_of.at(e.dst));
            }
        }
        std::ranges::sort(out);
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }

    // 形态二：使用处实例化的死实例（Extends
    // 锚外形态）——实例行挂 box.hpp（未编辑、不在本批 fresh 对账域），使
    // 用处（user.cpp 的包含）撤走后没有锚可用，票数渐进归零是唯一删除通
    // 道。编辑后与全量重建逐位等价。
    void equiv_use_site_instance_zero_vote(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "vote-instance"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_vote_corpus(
            tree,
            /*dual_entry=*/false,
            /*use_holder=*/true,
            /*with_shallow=*/false);

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "vote-instance baseline indexes full and clean");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "record||Base<Dead>|<tree>"),
            "vote-instance baseline has the use-site instance row");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "record||Dead|<tree>"),
            "vote-instance baseline has the argument row");

        // 编辑：user.cpp 撤走对 holder.hpp 的包含——使用处消失，实例行
        // （挂未编辑的 box.hpp）只能经票数归零删除。
        write_file(tree / "user.cpp", "int use_holder() { return 0; }\n");
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0,
            "vote-instance second run is incremental and clean");
        cg::test::check(
            r,
            !vote_corpus_has_symbol(db_inc, tree, "record||Base<Dead>|<tree>"),
            "zero-vote instance row erased (progressive convergence)");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "record||Base<Other>|<tree>"),
            "other TU's instance row unaffected");
        check_no_zero_vote_rows(r, db_inc);

        compare_full_reference(r, base, tree, db_inc, "vote-instance");
    }

    // 形态三：双编译条目一票一条目——删一条目行不死（剩一票），删两条
    // 目才死（票全撤）。
    void equiv_dup_entry_one_vote_per_entry(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "vote-dup-entry"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_vote_corpus(
            tree,
            /*dual_entry=*/true,
            /*use_holder=*/true,
            /*with_shallow=*/false);

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "vote-dup baseline indexes full and clean");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "record||Base<Dead>|<tree>"),
            "vote-dup baseline has the instance row (two votes)");

        // 第一步：cdb 删 -DVIEW_TWO 条目（文件保留、单条目存活）。
        {
            const fs::path cdb = tree / "compile_commands.json";
            write_file(cdb, drop_db_entry(read_file(cdb), "-DVIEW_TWO"));
        }
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0,
            "vote-dup entry-drop run is incremental and clean");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "record||Base<Dead>|<tree>"),
            "instance row survives dropping one of two entries");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_reference(r, base, tree, db_inc, "vote-dup-1");

        // 第二步：cdb 删 -DVIEW_ONE 条目（user.cpp 条目全退役）。
        {
            const fs::path cdb = tree / "compile_commands.json";
            write_file(cdb, drop_db_entry(read_file(cdb), "-DVIEW_ONE"));
        }
        const cg::graph::IndexSummary third = index_tree(tree, db_inc);
        cg::test::check(
            r,
            third.mode == "incremental" && third.failed == 0,
            "vote-dup entry-retire run is incremental and clean");
        cg::test::check(
            r,
            !vote_corpus_has_symbol(db_inc, tree, "record||Base<Dead>|<tree>"),
            "instance row dies only after every entry retired");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_reference(r, base, tree, db_inc, "vote-dup-2");
    }

    // 形态四：浅引用空壳留行——Dead 的定义体删尽（前置声明保留在
    // dead.hpp）后，行靠名字票（shallow.cpp 的前置声明+指针使用、
    // holder.hpp 基类子句的引用）保活。空壳行零分析产出是正确形态（名
    // 字层真实、查询不漏报），此处钉行为而非等价：从零全量重建在该中
    // 间态下不产出定义载荷——差异是记账制的既定语义；名字全没了（连
    // 声明都删）的终态则回到与全量重建等价。
    void behavior_shallow_reference_keeps_row(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "vote-shallow"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_vote_corpus(
            tree,
            /*dual_entry=*/false,
            /*use_holder=*/true,
            /*with_shallow=*/true);

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "vote-shallow baseline indexes full and clean");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "record||Dead|<tree>"),
            "vote-shallow baseline has the Dead row");

        // 第一步：只删定义体（前置声明保留）——定义票撤走、名字票
        // 保活，空壳行留下。
        write_file(
            tree / "dead.hpp",
            "#pragma once\n"
            "struct Dead;\n");
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0,
            "vote-shallow definition-drop run is incremental and clean");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "record||Dead|<tree>"),
            "shallow references keep the shell row alive");
        check_no_zero_vote_rows(r, db_inc);

        // 第二步：名字全没了（shallow.cpp 的前置声明、holder.hpp 的基
        // 类子句一并删）→ 票归零删行。user.cpp 同步去掉对已删成员的使
        // 用（保持解析成功）。
        write_file(tree / "shallow.cpp", "int unrelated() { return 1; }\n");
        write_file(
            tree / "holder.hpp",
            "#pragma once\n"
            "struct Holder\n"
            "{\n"
            "};\n");
        write_file(
            tree / "user.cpp",
            "#include \"holder.hpp\"\n"
            "Holder g_holder;\n"
            "int use_holder() { return 0; }\n");
        const cg::graph::IndexSummary third = index_tree(tree, db_inc);
        cg::test::check(
            r,
            third.mode == "incremental" && third.failed == 0,
            "vote-shallow final run is incremental and clean");
        cg::test::check(
            r,
            !vote_corpus_has_symbol(db_inc, tree, "record||Dead|<tree>"),
            "row dies once even the last declaration is gone");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_reference(r, base, tree, db_inc, "vote-shallow");
    }

    // 形态四b：浅引用站点在头文件（浅引用的常态位置）——引用者条目的
    // 任何无关重解析都不得撤走这张票。头文件站点的 uses 边在增量批不
    // 重发（站点未重写、边行仍在库内），名字证据真实：差集撤票的新票
    // 集必须并入存活边目标面，否则单票空壳行当批即被归零删除（实测缺
    // 陷形态：run2 行在、run3 行不在，行为不可预期）。
    void behavior_shallow_reference_header_site(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "vote-shallow-header"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        // 浅引用载体全部在头文件：前置声明 + 带定义体的指针使用。
        write_file(
            tree / "ref.hpp",
            "#pragma once\n"
            "struct Dead;\n"
            "inline int probe(Dead* f) { return f ? 1 : 0; }\n");
        write_file(
            tree / "lib.cpp",
            "#include \"ref.hpp\"\n"
            "struct Dead\n"
            "{\n"
            "    int x;\n"
            "};\n");
        write_file(
            tree / "user.cpp",
            "#include \"ref.hpp\"\n"
            "int main() { return probe(nullptr); }\n");
        write_file(
            tree / "compile_commands.json",
            "[\n"
            "  {\"directory\": \".\", \"file\": \"lib.cpp\", \"command\": "
            "\"c++ -std=c++23 -I . -c lib.cpp -o lib.o\"},\n"
            "  {\"directory\": \".\", \"file\": \"user.cpp\", \"command\": "
            "\"c++ -std=c++23 -I . -c user.cpp -o user.o\"}\n]");

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "shallow-header baseline indexes full and clean");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "record||Dead|<tree>"),
            "shallow-header baseline has the Dead row");
        check_no_zero_vote_rows(r, db_inc);

        // 第一步：lib.cpp 删定义体（ref.hpp 不动）——定义票撤走、头文件
        // 站点的 uses 票保活，空壳行留下（site_writable 拒绝的边目标面
        // 续票）。
        write_file(
            tree / "lib.cpp",
            "#include \"ref.hpp\"\n"
            "int pad() { return 0; }\n");
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0,
            "shallow-header definition-drop run is incremental and clean");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "record||Dead|<tree>"),
            "header-site shallow vote keeps the shell row alive");
        check_no_zero_vote_rows(r, db_inc);

        // 第二步（缺陷形态）：user.cpp 无关编辑（尾注）——引用者条目重
        // 解析，ref.hpp 站点的 uses 边未重写，活票必须仍在（不得被差集
        // 撤票主动撤走）。
        write_file(
            tree / "user.cpp",
            "#include \"ref.hpp\"\n"
            "int main() { return probe(nullptr); }\n"
            "// trailing comment edit: re-parse user.cpp only\n");
        const cg::graph::IndexSummary third = index_tree(tree, db_inc);
        cg::test::check(
            r,
            third.mode == "incremental" && third.failed == 0,
            "shallow-header unrelated-edit run is incremental and clean");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "record||Dead|<tree>"),
            "unrelated re-parse of the referencing entry must not retract "
            "the header-site vote");
        check_no_zero_vote_rows(r, db_inc);

        // 第三步（终态）：ref.hpp 的前置声明与使用一并删（名字全没），
        // 票归零删行，回到与全量重建等价。头文件换成有载荷的替代内容
        // （Marker），保持两侧 files 投影同形（清空但仍被包含的头文件行
        // 是与票数无关的既有形态差异，不进本用例的等价面）。
        write_file(
            tree / "ref.hpp",
            "#pragma once\n"
            "struct Marker\n"
            "{\n"
            "    int t;\n"
            "};\n");
        write_file(
            tree / "user.cpp",
            "#include \"ref.hpp\"\n"
            "int main() { Marker m; return m.t; }\n");
        const cg::graph::IndexSummary fourth = index_tree(tree, db_inc);
        cg::test::check(
            r,
            fourth.mode == "incremental" && fourth.failed == 0,
            "shallow-header final run is incremental and clean");
        cg::test::check(
            r,
            !vote_corpus_has_symbol(db_inc, tree, "record||Dead|<tree>"),
            "row dies once the header-site declaration itself is gone");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_reference(r, base, tree, db_inc, "shallow-header");
    }

    // 形态六：发射者条目编译失败（旧票保留）+ 同文件宏剥离条目成功——
    // 失败条目上批发射过的键不得被判成缺席死亡（"父被伪死"会让父锚绕
    // 过票数直删名字还在的子行——实测缺陷形态：#ifdef 块
    // 里 void Api::run(){} 文本还在、失败条目的票保留，run 行却被父锚
    // 删除）。终态判定对失败条目取保守方向：历史票键视为 survives，行
    // 留票数渐进通道裁决；名字真没了（宏块删除+重试成功）时归零删行，
    // 与全量重建等价。
    void behavior_failed_entry_macro_keeps_children(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "vote-failed-entry"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "lib.hpp",
            "#pragma once\n"
            "struct Marker\n"
            "{\n"
            "    int tag;\n"
            "};\n"
            "struct Api\n"
            "{\n"
            "    void run();\n"
            "};\n");
        write_file(
            tree / "impl.cpp",
            "#include \"lib.hpp\"\n"
            "#ifdef BUILD_RUN\n"
            "void Api::run() {}\n"
            "#endif\n"
            "int always() { Marker m; return m.tag; }\n");
        write_file(tree / "main.cpp", "int main() { return 0; }\n");
        // 双编译条目：-DBUILD_RUN 发射 Api::run 的类外定义，无宏条目
        // 把它剥离。
        write_file(
            tree / "compile_commands.json",
            "[\n"
            "  {\"directory\": \".\", \"file\": \"impl.cpp\", \"command\": "
            "\"c++ -std=c++23 -DBUILD_RUN -I . -c impl.cpp -o impl1.o\"},\n"
            "  {\"directory\": \".\", \"file\": \"impl.cpp\", \"command\": "
            "\"c++ -std=c++23 -I . -c impl.cpp -o impl2.o\"},\n"
            "  {\"directory\": \".\", \"file\": \"main.cpp\", \"command\": "
            "\"c++ -std=c++23 -c main.cpp -o main.o\"}\n]");

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "failed-entry baseline indexes full and clean");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "record||Api|<tree>"),
            "failed-entry baseline has the Api row");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "method|Api|run|<tree>"),
            "failed-entry baseline has the out-of-line run row");
        check_no_zero_vote_rows(r, db_inc);

        // 第一步：lib.hpp 删 Api 定义（Marker 保留）——宏条目编译失败
        // （类外定义需要 Api 定义）、无宏条目成功（#ifdef 剥离）。失败
        // 条目的旧票有效：Api 行与 run 行都必须活（修复前 run 行被父锚
        // 绕过票数直删）。
        write_file(
            tree / "lib.hpp",
            "#pragma once\n"
            "struct Marker\n"
            "{\n"
            "    int tag;\n"
            "};\n");
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 1,
            "failed-entry parent-drop run is incremental with the macro "
            "entry failing");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "record||Api|<tree>"),
            "parent row survives on the failed entry's retained vote");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "method|Api|run|<tree>"),
            "child row survives: anchors must not bypass the vote channel "
            "when every surviving vote comes from a failed entry");
        check_no_zero_vote_rows(r, db_inc);

        // 第二步（终态）：impl.cpp 删 #ifdef 块——宏条目内容变化强制重
        // 试、编译成功且不再发射 run；失败票随差集撤走，run/Api 归零删
        // 行，与全量重建等价。
        write_file(
            tree / "impl.cpp",
            "#include \"lib.hpp\"\n"
            "int always() { Marker m; return m.tag; }\n");
        const cg::graph::IndexSummary third = index_tree(tree, db_inc);
        cg::test::check(
            r,
            third.mode == "incremental" && third.failed == 0,
            "failed-entry recovery run is incremental and clean");
        cg::test::check(
            r,
            !vote_corpus_has_symbol(db_inc, tree, "record||Api|<tree>"),
            "Api row dies once the name is truly gone");
        cg::test::check(
            r,
            !vote_corpus_has_symbol(db_inc, tree, "method|Api|run|<tree>"),
            "run row dies once its last emitter succeeds without it");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_reference(r, base, tree, db_inc, "failed-entry");
    }

    // 键漂移侦查件的复现实验（lambda 行号键漂移）：lambda 的
    // unique_key 内嵌行号（operator()@L<file>:<line>），文件顶部插入
    // 一行使全部行号位移——同文件重解析后旧行键失配（票归零删除）、
    // 新行按新行号建立。本用例实测漂移的库内终态：若增量库与全量
    // 重建逐位等价（观察者闭包把引用 lambda 的全部站点带进重写面），
    // 则漂移无终态实害——键格式变更（影响 callee_key/target_key/
    // analysis_slots 等全链文本契约）可记档不实施；不等价则暴露实害，
    // 作为实施键稳定化的红灯证据。
    void equiv_lambda_line_key_drift(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "lambda-drift"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "head.hpp",
            "#pragma once\n"
            "inline int call_cb(int seed)\n"
            "{\n"
            "    auto cb = [seed](int add) { return seed + add; };\n"
            "    return cb(1);\n"
            "}\n");
        write_file(
            tree / "user.cpp",
            "#include \"head.hpp\"\n"
            "int run() { return call_cb(40); }\n");
        write_file(tree / "main.cpp", "int main() { return 0; }\n");
        write_file(
            tree / "compile_commands.json",
            "[\n"
            "  {\"directory\": \".\", \"file\": \"user.cpp\", \"command\": "
            "\"c++ -std=c++23 -I . -c user.cpp -o user.o\"},\n"
            "  {\"directory\": \".\", \"file\": \"main.cpp\", \"command\": "
            "\"c++ -std=c++23 -I . -c main.cpp -o main.o\"}\n]");

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "lambda-drift baseline indexes full and clean");
        // 基线锚点：lambda 行存在于已知行号（head.hpp 第 4 行）。
        cg::test::check(
            r,
            vote_corpus_has_symbol(
                db_inc,
                tree,
                "function||operator()@L<tree>"),
            "lambda-drift baseline has the lambda row");
        std::string old_key;
        for (const std::string& key : stripped_symbol_keys(db_inc, tree))
        {
            if (key.starts_with("function||operator()@L<tree>"))
            {
                old_key = key;
                break;
            }
        }
        cg::test::check(
            r,
            !old_key.empty(),
            "lambda-drift captured the baseline lambda key");

        // 编辑：文件顶部插入一行注释——lambda 行号 +1，键漂移。
        write_file(
            tree / "head.hpp",
            "// inserted line: shifts every body line down by one\n"
            "#pragma once\n"
            "inline int call_cb(int seed)\n"
            "{\n"
            "    auto cb = [seed](int add) { return seed + add; };\n"
            "    return cb(1);\n"
            "}\n");
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0,
            "lambda-drift second run is incremental and clean");

        // 侦查断言一：旧键行已随票归零消失（同文件重写面覆盖）。
        {
            bool old_row_alive = false;
            for (const std::string& key : stripped_symbol_keys(db_inc, tree))
            {
                if (key == old_key)
                {
                    old_row_alive = true;
                }
            }
            cg::test::check(
                r,
                !old_row_alive,
                "lambda-drift old line-numbered row erased");
        }
        // 侦查断言二：新键行在（新行号），观察者（user.cpp 的站点）
        // 随闭包重解析。
        cg::test::check(
            r,
            vote_corpus_has_symbol(
                db_inc,
                tree,
                "function||operator()@L<tree>"),
            "lambda-drift new line-numbered row established");
        check_no_zero_vote_rows(r, db_inc);

        // 侦查断言三（核心）：增量终态 == 全量重建——漂移不产生库内
        // 终态差异（实害判定）。
        compare_full_reference(r, base, tree, db_inc, "lambda-drift");
    }

    // 三锚删除件·Specializes 反向锚：确死主模板（编辑文件上精确比对判死）的
    // 实例行（specializes 入边 src，键内嵌主模板拼写）在判死域内被速判
    // 删除。与票数归零通道行为等价（速判+防御双通道），测试钉形态与
    // 全量等价。
    void equiv_specializes_anchor_instance_rows(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "spec-anchor"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "tpl.hpp",
            "#pragma once\n"
            "struct Marker\n"
            "{\n"
            "    int tag;\n"
            "};\n"
            "template <class T> struct Widget\n"
            "{\n"
            "    T v;\n"
            "};\n");
        write_file(
            tree / "user.cpp",
            "#include \"tpl.hpp\"\n"
            "struct Instance : Widget<int>\n"
            "{\n"
            "};\n"
            "Instance g_inst;\n"
            "int use_w() { return g_inst.v; }\n");
        write_file(
            tree / "cleaner.cpp",
            "#include \"tpl.hpp\"\n"
            "Marker g_marker;\n");
        write_file(tree / "main.cpp", "int main() { return 0; }\n");
        write_file(
            tree / "compile_commands.json",
            "[\n"
            "  {\"directory\": \".\", \"file\": \"user.cpp\", \"command\": "
            "\"c++ -std=c++23 -I . -c user.cpp -o user.o\"},\n"
            "  {\"directory\": \".\", \"file\": \"cleaner.cpp\", \"command\": "
            "\"c++ -std=c++23 -I . -c cleaner.cpp -o cleaner.o\"},\n"
            "  {\"directory\": \".\", \"file\": \"main.cpp\", \"command\": "
            "\"c++ -std=c++23 -I . -c main.cpp -o main.o\"}\n]");

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "spec-anchor baseline indexes full and clean");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "record||Widget<int>|<tree>"),
            "spec-anchor baseline has the implicit instance row");

        // 编辑：删主模板（Marker 保留，保持 tpl.hpp 在 fresh 对账域内）；
        // user.cpp 同批删除实例化点（保持解析成功）。
        write_file(
            tree / "tpl.hpp",
            "#pragma once\n"
            "struct Marker\n"
            "{\n"
            "    int tag;\n"
            "};\n");
        write_file(
            tree / "user.cpp",
            "#include \"tpl.hpp\"\n"
            "int use_w() { return 0; }\n");
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0,
            "spec-anchor second run is incremental and clean");
        cg::test::check(
            r,
            !vote_corpus_has_symbol(db_inc, tree, "record||Widget<int>|<tree>"),
            "instance row of the dead primary template erased");
        cg::test::check(
            r,
            !vote_corpus_has_symbol(db_inc, tree, "record||Widget|<tree>"),
            "dead primary template row erased");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "record||Marker|<tree>"),
            "untouched marker row survives");
        check_no_zero_vote_rows(r, db_inc);

        compare_full_reference(r, base, tree, db_inc, "spec-anchor");
    }

    // 三锚删除件·父符号锚：确死父（编辑文件上精确比对判死）的跨文件子行（键
    // scope 内嵌父名——类外定义挂在别的文件）速判删除；孙行随 parent_id
    // 级联消失。与票数通道行为等价，测试钉形态与全量等价。
    void equiv_parent_anchor_cross_file_children(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "parent-anchor"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "outer.hpp",
            "#pragma once\n"
            "struct Marker\n"
            "{\n"
            "    int tag;\n"
            "};\n"
            "struct Outer\n"
            "{\n"
            "    int plain;\n"
            "    struct Inner\n"
            "    {\n"
            "        int deep;\n"
            "        int deep_twice(int v);\n"
            "    };\n"
            "};\n");
        write_file(
            tree / "outer.cpp",
            "#include \"outer.hpp\"\n"
            "int Outer::Inner::deep_twice(int v) { return v * 2; }\n");
        write_file(
            tree / "cleaner.cpp",
            "#include \"outer.hpp\"\n"
            "Marker g_marker;\n");
        write_file(tree / "main.cpp", "int main() { return 0; }\n");
        write_file(
            tree / "compile_commands.json",
            "[\n"
            "  {\"directory\": \".\", \"file\": \"outer.cpp\", \"command\": "
            "\"c++ -std=c++23 -I . -c outer.cpp -o outer.o\"},\n"
            "  {\"directory\": \".\", \"file\": \"cleaner.cpp\", \"command\": "
            "\"c++ -std=c++23 -I . -c cleaner.cpp -o cleaner.o\"},\n"
            "  {\"directory\": \".\", \"file\": \"main.cpp\", \"command\": "
            "\"c++ -std=c++23 -I . -c main.cpp -o main.o\"}\n]");

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "parent-anchor baseline indexes full and clean");
        cg::test::check(
            r,
            vote_corpus_has_symbol(
                db_inc,
                tree,
                "method|Outer::Inner|deep_twice|<tree>"),
            "parent-anchor baseline has the out-of-line child row");

        // 编辑：outer.hpp 删 Outer 全家（Marker 保留保持 fresh 面）；
        // outer.cpp 同批删类外定义（保持解析成功）。
        write_file(
            tree / "outer.hpp",
            "#pragma once\n"
            "struct Marker\n"
            "{\n"
            "    int tag;\n"
            "};\n");
        write_file(
            tree / "outer.cpp",
            "#include \"outer.hpp\"\n"
            "int helper() { Marker m; return m.tag; }\n");
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0,
            "parent-anchor second run is incremental and clean");
        cg::test::check(
            r,
            !vote_corpus_has_symbol(db_inc, tree, "record||Outer|<tree>"),
            "dead parent row erased");
        cg::test::check(
            r,
            !vote_corpus_has_symbol(
                db_inc,
                tree,
                "method|Outer::Inner|deep_twice|<tree>"),
            "cross-file out-of-line child erased with its parent");
        check_no_zero_vote_rows(r, db_inc);

        compare_full_reference(r, base, tree, db_inc, "parent-anchor");
    }

    // 形态五：崩溃一致性——撤票差集循环中途硬杀进程（CCG_TEST_CRASH_
    // IN_CONTRIB 注入点在第二个条目的撤票前 abort），未提交事务的部分
    // 撤票必须整体蒸发；重启后票账与崩溃前逐位一致（无零票行、无错乱
    // 票数），同一编辑的再次索引收敛到与全量重建等价。
    void behavior_contribution_crash_consistency(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "vote-crash"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_vote_corpus(
            tree,
            /*dual_entry=*/true,
            /*use_holder=*/true,
            /*with_shallow=*/false);

        // CLI 子进程与进程内索引共用同一配置目录（--config vote-crash
        // -o base），库路径即 <base>/vote-crash/ccg.db。
        fs::create_directories(base / "vote-crash");
        const fs::path                db_inc = base / "vote-crash" / "ccg.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "vote-crash baseline indexes full and clean");
        const std::int64_t baseline_symbols = [&]
        {
            db::GraphStore store{db_inc.string()};
            return cg::db::symbol_count(store);
        }();

        // 同形态二的编辑（两条目批，注入点恰好落在第二 entry 撤票前）。
        write_file(tree / "user.cpp", "int use_holder() { return 0; }\n");

        // 子进程硬杀：ccg index 同树同库，贡献记账循环第二个条目前
        // abort（Windows abort 常态码 3；任何非零退出都算命中注入点）。
        const fs::path ccg_exe{CCG_EXE};
        cg::test::check(
            r,
            fs::exists(ccg_exe),
            std::format("ccg found at {}", ccg_exe.string()));
        if (!fs::exists(ccg_exe))
        {
            return;
        }
        cg::util::platform::ChildRunSpec spec;
#if defined(_WIN32)
        spec.cmdline = std::format(
            L"cmd /c set CCG_TEST_CRASH_IN_CONTRIB=1&& \"{}\" index "
            L"\"{}\" --config vote-crash -o \"{}\" --compile-commands "
            L"\"{}\"",
            ccg_exe.wstring(),
            tree.wstring(),
            base.wstring(),
            (tree / "compile_commands.json").wstring());
        spec.cwd = tree.wstring();
#else
        const cg::test::EnvScope crash_env{"CCG_TEST_CRASH_IN_CONTRIB"};
        crash_env.set("1");
        spec.argv = {ccg_exe.string(), "index", tree.string(), "--config",
                     "vote-crash", "-o", base.string(), "--compile-commands",
                     (tree / "compile_commands.json").string()};
        spec.cwd = tree.string();
#endif
        const cg::util::platform::ChildRunResult crashed =
            cg::util::platform::run_child(spec);
#if !defined(_WIN32)
        crash_env.restore();
#endif
        cg::test::check(
            r,
            crashed.started && crashed.exit_code != 0,
            std::format(
                "crashed indexer exited nonzero (started={}, rc={})",
                crashed.started,
                crashed.exit_code));

        // 崩溃后库一致：行集与基线逐位一致（未提交事务全部蒸发），
        // 票账不变量成立。
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                cg::db::symbol_count(store) == baseline_symbols,
                "crash rolled back: symbol rows identical to baseline");
        }
        check_no_zero_vote_rows(r, db_inc);

        // 重跑同一编辑（不带注入）：收敛到与全量重建等价。
        const cg::graph::IndexSummary after = index_tree(tree, db_inc);
        cg::test::check(
            r,
            after.mode == "incremental" && after.failed == 0,
            "post-crash re-index is incremental and clean");
        cg::test::check(
            r,
            !vote_corpus_has_symbol(db_inc, tree, "record||Base<Dead>|<tree>"),
            "post-crash re-index converges (instance row erased)");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_reference(r, base, tree, db_inc, "vote-crash");
    }

    // 清扫复活的行生命周期：可达性清扫删掉的文件行，同一路径再次
    // 成为解析输入时必须按首见语义复活（file_id_of 的 miss 分支重新
    // upsert 拿新 id）——清扫行删除时的缓存逐出保证路径→id 解析面
    /** @brief 编译数据库中单个主文件的完整命令覆盖项。 */
    struct CdbCommandOverride
    {
        std::string_view file;
        std::string_view command;
    };

    /// 按给定 TU 清单覆写树的 compile_commands.json；覆盖项按主文件名匹配。
    void write_cdb_listing(
        const fs::path&                           tree,
        std::initializer_list<const char*>        tus,
        std::initializer_list<CdbCommandOverride> overrides = {})
    {
        std::string cdb = "[\n";
        bool        first = true;
        for (const char* tu : tus)
        {
            if (!first)
            {
                cdb += ",\n";
            }
            first = false;
            std::string command =
                std::format("c++ -std=c++23 -I . -c {} -o {}.o", tu, tu);
            for (const CdbCommandOverride& ov : overrides)
            {
                if (ov.file == tu)
                {
                    command = std::string{ov.command};
                    break;
                }
            }
            cdb += std::format(
                "  {{\"directory\": \".\", \"file\": \"{}\", "
                "\"command\": \"{}\"}}",
                tu,
                command);
        }
        write_file(tree / "compile_commands.json", cdb + "\n]\n");
    }

    /// 库内是否存在以给定后缀结尾的文件行。
    [[nodiscard]]
    auto db_has_file_suffix(const fs::path& db, std::string_view suffix) -> bool
    {
        db::GraphStore store{db.string()};
        for (const db::FileRow& fr : db::all_files(store))
        {
            if (fr.path.ends_with(suffix))
            {
                return true;
            }
        }
        return false;
    }

    /// 库内以给定后缀定位的文件行编号；缺行时为 0。
    [[nodiscard]]
    auto db_file_id_of_suffix(const fs::path& db, std::string_view suffix)
        -> db::FileId
    {
        db::GraphStore store{db.string()};
        for (const db::FileRow& fr : db::all_files(store))
        {
            if (fr.path.ends_with(suffix))
            {
                return fr.id;
            }
        }
        return 0;
    }

    /// 库内是否有指定名符号挂在以后缀定位的文件行上。
    [[nodiscard]]
    auto db_symbol_in_file(
        const fs::path&  db,
        std::string_view name,
        std::string_view file_suffix) -> bool
    {
        db::GraphStore                store{db.string()};
        std::optional<cg::db::FileId> fid;
        for (const db::FileRow& fr : db::all_files(store))
        {
            if (fr.path.ends_with(file_suffix))
            {
                fid = fr.id;
                break;
            }
        }
        if (!fid.has_value())
        {
            return false;
        }
        for (const db::FullSymbolRow& s : db::all_symbol_rows(store))
        {
            if (s.name == name && s.file_id == *fid)
            {
                return true;
            }
        }
        return false;
    }

    // 不把死 id 回流进外键列。三幕钉行为：头文件随唯一引用条目入库
    // （符号挂头行）→ 条目退役触发清扫（头行与闭包符号级联删除）→
    // 新 TU 重新包含同一头：行复活、符号重挂、提交零外键失败、票账
    // 无零票行。
    void behavior_swept_file_row_resurrects_on_reuse(R& r)
    {
        if (cg::clang::driver_info().driver.empty())
        {
            cg::test::check(
                r,
                true,
                "swept-file resurrection skipped: no clang driver");
            return;
        }
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "sweep-resurrect"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "util_swept.hpp",
            "#pragma once\n"
            "struct SweptReviveAnchor\n"
            "{\n"
            "    int v;\n"
            "};\n"
            "inline int swept_revive_answer()\n"
            "{\n"
            "    return 7;\n"
            "}\n");
        write_file(
            tree / "alpha.cpp",
            "#include \"util_swept.hpp\"\n"
            "int alpha_run()\n"
            "{\n"
            "    SweptReviveAnchor a{1};\n"
            "    return a.v + swept_revive_answer() - 8;\n"
            "}\n");
        write_file(tree / "beta.cpp", "int beta_run() { return 1; }\n");
        write_file(
            tree / "gamma.cpp",
            "#include \"util_swept.hpp\"\n"
            "int gamma_run()\n"
            "{\n"
            "    SweptReviveAnchor g{2};\n"
            "    return g.v + swept_revive_answer() - 9;\n"
            "}\n");
        const fs::path db_inc = base / "inc.db";

        // 第一幕：alpha（唯一引用者）+ beta 入库，头行带闭包符号。
        write_cdb_listing(tree, {"alpha.cpp", "beta.cpp"});
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "sweep-resurrect baseline indexes full and clean");
        cg::test::check(
            r,
            db_has_file_suffix(db_inc, "/util_swept.hpp")
                && db_symbol_in_file(
                    db_inc,
                    "SweptReviveAnchor",
                    "/util_swept.hpp")
                && db_symbol_in_file(
                    db_inc,
                    "swept_revive_answer",
                    "/util_swept.hpp"),
            "baseline stores the header row with its closure symbols "
            "attached");

        // 第二幕：alpha 条目退役（文件保留在盘上）——头文件失去全部
        // include 边与符号写入面，与 alpha 行一起被可达性清扫删除。
        write_cdb_listing(tree, {"beta.cpp"});
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0
                && second.purged_files == 2
                && second.reachability_sweeps_skipped == 0,
            std::format(
                "retiring the only referencing entry sweeps both rows "
                "(mode {}, failed {}, purged {}, sweeps skipped {})",
                second.mode,
                second.failed,
                second.purged_files,
                second.reachability_sweeps_skipped));
        cg::test::check(
            r,
            !db_has_file_suffix(db_inc, "/util_swept.hpp")
                && !db_has_file_suffix(db_inc, "/alpha.cpp")
                && !db_symbol_in_file(
                    db_inc,
                    "SweptReviveAnchor",
                    "/util_swept.hpp"),
            "swept header row and its closure symbols are gone");

        // 第三幕：新 TU 重新包含同一头——行复活、符号重挂、外键列
        // 全部指向活行（死 id 回流即 FOREIGN KEY 整批回滚，这里以
        // 异常形态显形）。
        write_cdb_listing(tree, {"beta.cpp", "gamma.cpp"});
        bool                    commit_blew = false;
        cg::graph::IndexSummary third{};
        try
        {
            third = index_tree(tree, db_inc);
        }
        catch (...)
        {
            commit_blew = true;
        }
        cg::test::check(
            r,
            !commit_blew && third.mode == "incremental" && third.failed == 0,
            std::format(
                "reused header commits cleanly (exception {}, mode {}, "
                "failed {})",
                commit_blew,
                third.mode,
                third.failed));
        cg::test::check(
            r,
            db_has_file_suffix(db_inc, "/util_swept.hpp")
                && !db_has_file_suffix(db_inc, "/alpha.cpp")
                && db_symbol_in_file(
                    db_inc,
                    "SweptReviveAnchor",
                    "/util_swept.hpp")
                && db_symbol_in_file(
                    db_inc,
                    "swept_revive_answer",
                    "/util_swept.hpp"),
            "swept header row resurrects with re-attached closure "
            "symbols while the retired main stays gone");
        check_no_zero_vote_rows(r, db_inc);
    }

    /** @brief 回调形参证据观测行（属主键、站点与贡献条目路径已展开）。 */
    struct EvidenceProbeRow
    {
        std::string  owner_key;
        std::string  inst_usr;
        int          param_index = 0;
        std::string  site_file;
        int          line = 0;
        int          col = 0;
        int          mode = 0;
        std::string  related_key;
        int          related_param = -1;
        std::string  related_inst_usr;
        std::int64_t entry_id = 0;
        std::string  entry_file;
    };

    /** @brief 读出库内全部回调形参证据并展开符号键与文件路径。 */
    [[nodiscard]]
    auto callback_evidence_rows(const fs::path& db_file)
        -> std::vector<EvidenceProbeRow>
    {
        db::GraphStore                    store{db_file.string()};
        std::map<db::FileId, std::string> file_path;
        for (const db::FileRow& row : db::all_files(store))
        {
            file_path.emplace(row.id, row.path);
        }
        std::vector<EvidenceProbeRow> out;
        for (const db::CallbackParamEvidenceRow& row :
             store.all_callback_param_evidence())
        {
            const auto owner = db::get_symbol(store, row.owner_id);
            const auto site = file_path.find(row.file_id);
            const auto entry = file_path.find(row.entry_file_id);
            out.push_back(
                {.owner_key = owner ? owner->unique_key : std::string{},
                 .inst_usr = row.inst_usr,
                 .param_index = row.param_index,
                 .site_file =
                     site != file_path.end() ? site->second : std::string{},
                 .line = row.line,
                 .col = row.col,
                 .mode = row.mode,
                 .related_key = row.related_key,
                 .related_param = row.related_param,
                 .related_inst_usr = row.related_inst_usr,
                 .entry_id = row.entry_id,
                 .entry_file =
                     entry != file_path.end() ? entry->second : std::string{}});
        }
        return out;
    }

    /** @brief 一条证据观测的完整文本签名（含实例、站点坐标与条目身份）。 */
    [[nodiscard]]
    auto evidence_probe_signature(const EvidenceProbeRow& row) -> std::string
    {
        return std::format(
            "{}|{}|p{}|{}|{}|{}|{}|rel:{}|rp:{}|rinst:{}|entry:{}|{}",
            row.owner_key,
            row.inst_usr,
            row.param_index,
            row.mode,
            row.site_file,
            row.line,
            row.col,
            row.related_key,
            row.related_param,
            row.related_inst_usr,
            row.entry_id,
            row.entry_file);
    }

    /** @brief 统计指定属主、条目后缀与种类的证据行数。 */
    [[nodiscard]]
    auto count_callback_evidence(
        const std::vector<EvidenceProbeRow>& rows,
        std::string_view                     owner_needle,
        std::string_view                     entry_suffix,
        int                                  mode) -> std::size_t
    {
        std::size_t count = 0;
        for (const EvidenceProbeRow& row : rows)
        {
            if (row.owner_key.find(owner_needle) != std::string::npos
                && row.entry_file.ends_with(entry_suffix) && row.mode == mode)
            {
                ++count;
            }
        }
        return count;
    }

    /** @brief 证据行里是否存在指定属主、条目后缀、种类与目标键片段的记录。 */
    [[nodiscard]]
    auto has_callback_evidence_row(
        const std::vector<EvidenceProbeRow>& rows,
        std::string_view                     owner_needle,
        std::string_view                     entry_suffix,
        int                                  mode,
        std::string_view                     related_needle,
        int                                  related_param,
        std::string_view                     site_suffix) -> bool
    {
        for (const EvidenceProbeRow& row : rows)
        {
            if (row.owner_key.find(owner_needle) != std::string::npos
                && row.entry_file.ends_with(entry_suffix) && row.mode == mode
                && row.related_key.find(related_needle) != std::string::npos
                && row.related_param == related_param
                && row.site_file.ends_with(site_suffix))
            {
                return true;
            }
        }
        return false;
    }

    /**
     * @brief 写入含回调形参证据的头文件共享读者语料（头文件与编译数据库）。
     *
     * @param tree      语料根目录。
     * @param a_forward 为真时 a.cpp 的命令定义 FORWARD_HOOK（走转交分支）。
     * @param tus       编译数据库里的主文件清单（a.cpp/b.cpp/c.cpp）。
     */
    void write_callback_evidence_corpus(
        const fs::path&                    tree,
        const bool                         a_forward,
        std::initializer_list<const char*> tus)
    {
        fs::create_directories(tree);
        write_file(
            tree / "cb.hpp",
            "#pragma once\n"
            "#include <functional>\n"
            "\n"
            "using Hook = std::function<void()>;\n"
            "\n"
            "inline void take_hook(Hook cb) { (void)cb; }\n"
            "\n"
            "inline Hook g_hook_slot;\n"
            "\n"
            "inline void install_hook(Hook cb)\n"
            "{\n"
            "#ifdef FORWARD_HOOK\n"
            "    take_hook(std::move(cb));\n"
            "#else\n"
            "    g_hook_slot = std::move(cb);\n"
            "#endif\n"
            "}\n");
        if (!a_forward)
        {
            write_cdb_listing(tree, tus);
            return;
        }
        const std::string forward_command =
            "c++ -std=c++23 -I . -DFORWARD_HOOK -c a.cpp -o a.cpp.o";
        write_cdb_listing(
            tree,
            tus,
            {CdbCommandOverride{"a.cpp", std::string_view{forward_command}}});
    }

    /** @brief 写入共享头文件的三个读者源文件。 */
    void write_callback_evidence_readers(const fs::path& tree)
    {
        fs::create_directories(tree);
        write_file(
            tree / "a.cpp",
            "#include \"cb.hpp\"\n"
            "int a_anchor() { return 0; }\n");
        write_file(
            tree / "b.cpp",
            "#include \"cb.hpp\"\n"
            "int b_anchor() { return 0; }\n");
        write_file(
            tree / "c.cpp",
            "#include \"cb.hpp\"\n"
            "int c_anchor() { return 0; }\n");
    }

    /**
     * @brief 共享头文件的回调形参证据：按条目替换、按文件清除与符号复活。
     *
     * @internal 同一头文件内联函数被两个宏上下文不同的读者看到时，各条目
     *           各记自己的证据行；改一个读者只替换该条目，另一读者的行与
     *           符号票保留；头文件改写按证据文件清除后重发；最后读者离开
     *           后符号与证据删除，新读者重新包含时复活。
     */
    void behavior_callback_param_evidence_shared_header(R& r)
    {
        if (cg::clang::driver_info().driver.empty())
        {
            cg::test::check(
                r,
                true,
                "callback evidence shared-header skipped: no clang driver");
            return;
        }
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "callback-evidence"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        const fs::path  db_inc = base / "inc.db";
        write_callback_evidence_readers(tree);
        write_callback_evidence_corpus(tree, true, {"a.cpp", "b.cpp"});

        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "callback evidence baseline indexes full and clean");
        cg::test::check(
            r,
            db_symbol_in_file(db_inc, "install_hook", "/cb.hpp"),
            "shared header function symbol is present after baseline");
        const std::vector<EvidenceProbeRow> initial =
            callback_evidence_rows(db_inc);
        cg::test::check(
            r,
            initial.size() == 2
                && count_callback_evidence(
                       initial,
                       "|install_hook|",
                       "/a.cpp",
                       db::callback_param_mode_forwarded)
                       == 1
                && count_callback_evidence(
                       initial,
                       "|install_hook|",
                       "/b.cpp",
                       db::callback_param_mode_stored)
                       == 1,
            "two readers in different macro contexts record their own "
            "evidence rows");
        cg::test::check(
            r,
            has_callback_evidence_row(
                initial,
                "|install_hook|",
                "/a.cpp",
                db::callback_param_mode_forwarded,
                "|take_hook|",
                0,
                "/cb.hpp")
                && has_callback_evidence_row(
                    initial,
                    "|install_hook|",
                    "/b.cpp",
                    db::callback_param_mode_stored,
                    "",
                    -1,
                    "/cb.hpp"),
            "forwarded and stored evidence rows keep their target details and "
            "header site");

        append_file(tree / "a.cpp", "int a_touched() { return 1; }\n");
        write_callback_evidence_corpus(tree, false, {"a.cpp", "b.cpp"});
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0,
            "editing one reader re-indexes incrementally and cleanly");
        const std::vector<EvidenceProbeRow> after_a =
            callback_evidence_rows(db_inc);
        cg::test::check(
            r,
            count_callback_evidence(
                after_a,
                "|install_hook|",
                "/a.cpp",
                db::callback_param_mode_forwarded)
                    == 0
                && count_callback_evidence(
                       after_a,
                       "|install_hook|",
                       "/a.cpp",
                       db::callback_param_mode_stored)
                       == 1
                && count_callback_evidence(
                       after_a,
                       "|install_hook|",
                       "/b.cpp",
                       db::callback_param_mode_stored)
                       == 1,
            "per-entry replacement removes the old branch and keeps the other "
            "reader's evidence");
        cg::test::check(
            r,
            db_symbol_in_file(db_inc, "install_hook", "/cb.hpp"),
            "the shared header symbol stays alive while another reader "
            "remains");

        append_file(tree / "cb.hpp", "// touched header\n");
        const cg::graph::IndexSummary third = index_tree(tree, db_inc);
        cg::test::check(
            r,
            third.mode == "incremental" && third.failed == 0,
            "rewriting the shared header re-indexes both readers cleanly");
        const std::vector<EvidenceProbeRow> after_header =
            callback_evidence_rows(db_inc);
        cg::test::check(
            r,
            after_header.size() == 2
                && count_callback_evidence(
                       after_header,
                       "|install_hook|",
                       "/a.cpp",
                       db::callback_param_mode_stored)
                       == 1
                && count_callback_evidence(
                       after_header,
                       "|install_hook|",
                       "/b.cpp",
                       db::callback_param_mode_stored)
                       == 1,
            "header rewrite clears evidence by site file and re-emits rows "
            "for every reader");

        write_file(tree / "b.cpp", "int b_anchor() { return 0; }\n");
        const cg::graph::IndexSummary fourth = index_tree(tree, db_inc);
        cg::test::check(
            r,
            fourth.mode == "incremental" && fourth.failed == 0,
            "removing the include from one reader indexes cleanly");
        const std::vector<EvidenceProbeRow> after_b =
            callback_evidence_rows(db_inc);
        cg::test::check(
            r,
            after_b.size() == 1
                && count_callback_evidence(
                       after_b,
                       "|install_hook|",
                       "/a.cpp",
                       db::callback_param_mode_stored)
                       == 1
                && count_callback_evidence(
                       after_b,
                       "|install_hook|",
                       "/b.cpp",
                       db::callback_param_mode_stored)
                       == 0
                && db_symbol_in_file(db_inc, "install_hook", "/cb.hpp"),
            "dropping one reader removes only its evidence while the last "
            "reader keeps the symbol");

        write_file(tree / "a.cpp", "int a_anchor() { return 0; }\n");
        const cg::graph::IndexSummary fifth = index_tree(tree, db_inc);
        cg::test::check(
            r,
            fifth.mode == "incremental" && fifth.failed == 0,
            "removing the last reader indexes cleanly");
        cg::test::check(
            r,
            callback_evidence_rows(db_inc).empty()
                && !db_symbol_in_file(db_inc, "install_hook", "/cb.hpp"),
            "last reader leaving deletes the shared function symbol and "
            "cascades its evidence rows");

        write_callback_evidence_corpus(
            tree,
            false,
            {"a.cpp", "b.cpp", "c.cpp"});
        const cg::graph::IndexSummary sixth = index_tree(tree, db_inc);
        cg::test::check(
            r,
            sixth.mode == "incremental" && sixth.failed == 0,
            "re-including the swept header from a new reader indexes cleanly");
        const std::vector<EvidenceProbeRow> revived =
            callback_evidence_rows(db_inc);
        cg::test::check(
            r,
            revived.size() == 1
                && db_symbol_in_file(db_inc, "install_hook", "/cb.hpp")
                && count_callback_evidence(
                       revived,
                       "|install_hook|",
                       "/c.cpp",
                       db::callback_param_mode_stored)
                       == 1,
            "swept header symbol and evidence revive for the new reader");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_reference(r, base, tree, db_inc, "callback-evidence");
    }

    const cg::test::Registrar reg_callback_param_evidence_shared_header{
        "incr.callback_param_evidence.shared_header",
        &behavior_callback_param_evidence_shared_header};

    /**
     * @brief 写入混合 C/C++ 回调形参证据语料的头文件：C++ 分支定义函数
     *        包装形参的转交证据，公共分支定义函数指针形参的存储与转交证据。
     */
    void write_mixed_callback_evidence_header(const fs::path& tree)
    {
        fs::create_directories(tree);
        write_file(
            tree / "mix_cb.hpp",
            "#pragma once\n"
            "#ifdef __cplusplus\n"
            "#include <functional>\n"
            "#include <utility>\n"
            "using MixCppHook = std::function<void()>;\n"
            "inline void mix_cpp_take(MixCppHook cb) { (void)cb; }\n"
            "inline void mix_cpp_install(MixCppHook cb)\n"
            "{\n"
            "    mix_cpp_take(std::move(cb));\n"
            "}\n"
            "#endif\n"
            "\n"
            "typedef void (*MixPlainHook)(void);\n"
            "static MixPlainHook g_mix_plain_slot = 0;\n"
            "static inline void mix_plain_take(MixPlainHook cb) { (void)cb; }\n"
            "static inline void mix_plain_install(MixPlainHook cb)\n"
            "{\n"
            "    g_mix_plain_slot = cb;\n"
            "}\n"
            "static inline void mix_plain_forward(MixPlainHook cb)\n"
            "{\n"
            "    mix_plain_take(cb);\n"
            "}\n");
    }

    /** @brief 写入混合 C/C++ 语料的三个读者源文件。 */
    void write_mixed_callback_evidence_readers(
        const fs::path& tree,
        const bool      a_includes,
        const bool      b_includes,
        const bool      c_present)
    {
        write_file(
            tree / "a.c",
            a_includes ? "#include \"mix_cb.hpp\"\n"
                         "int a_anchor(void) { return 0; }\n"
                       : "int a_anchor(void) { return 0; }\n");
        write_file(
            tree / "b.cpp",
            b_includes ? "#include \"mix_cb.hpp\"\n"
                         "int b_anchor() { return 0; }\n"
                       : "int b_anchor() { return 0; }\n");
        if (c_present)
        {
            write_file(
                tree / "c.cpp",
                "#include \"mix_cb.hpp\"\n"
                "int c_anchor() { return 0; }\n");
        }
    }

    /** @brief 混合 C/C++ 语料的编译数据库：a.c 用 C 编译器，其余用 C++。 */
    void write_mixed_callback_evidence_cdb(
        const fs::path&                    tree,
        std::initializer_list<const char*> tus)
    {
        write_cdb_listing(
            tree,
            tus,
            {CdbCommandOverride{
                "a.c",
                std::string_view{"cc -I . -std=c11 -c a.c -o a.o"}}});
    }

    /**
     * @brief 混合 C/C++ 共享头文件的回调形参证据生命周期。
     *
     * @internal 头文件在 __cplusplus 分支内定义函数包装形参的转交证据，公共
     *           分支定义函数指针形参的存储与转交证据；C 与 C++ 两个读者都
     *           包含它。验证改一个读者时另一读者的证据与符号保留、移除最后
     *           读者后删除、头文件改写按证据文件清除重发、重新包含后复活，
     *           并与全量重建逐表一致。
     */
    void behavior_callback_param_evidence_mixed_c_cxx(R& r)
    {
        if (cg::clang::driver_info().driver.empty())
        {
            cg::test::check(
                r,
                true,
                "mixed callback evidence skipped: no clang driver");
            return;
        }
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "callback-evidence-mixed"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        const fs::path  db_inc = base / "inc.db";
        const int       stored = db::callback_param_mode_stored;
        const int       forwarded = db::callback_param_mode_forwarded;
        write_mixed_callback_evidence_header(tree);
        write_mixed_callback_evidence_readers(tree, true, true, false);
        write_mixed_callback_evidence_cdb(tree, {"a.c", "b.cpp"});

        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "mixed callback evidence baseline indexes full and clean");
        cg::test::check(
            r,
            db_symbol_in_file(db_inc, "mix_plain_install", "/mix_cb.hpp")
                && db_symbol_in_file(db_inc, "mix_cpp_install", "/mix_cb.hpp"),
            "C and C++ readers both resolve the shared header functions");
        const std::vector<EvidenceProbeRow> initial =
            callback_evidence_rows(db_inc);
        cg::test::check(
            r,
            initial.size() == 5
                && count_callback_evidence(
                       initial,
                       "|mix_plain_install|",
                       "/a.c",
                       stored)
                       == 1
                && count_callback_evidence(
                       initial,
                       "|mix_plain_forward|",
                       "/a.c",
                       forwarded)
                       == 1
                && count_callback_evidence(
                       initial,
                       "|mix_plain_install|",
                       "/b.cpp",
                       stored)
                       == 1
                && count_callback_evidence(
                       initial,
                       "|mix_plain_forward|",
                       "/b.cpp",
                       forwarded)
                       == 1
                && count_callback_evidence(
                       initial,
                       "|mix_cpp_install|",
                       "/b.cpp",
                       forwarded)
                       == 1,
            "C reader and C++ reader each record their own evidence rows");
        cg::test::check(
            r,
            has_callback_evidence_row(
                initial,
                "|mix_plain_forward|",
                "/a.c",
                forwarded,
                "|mix_plain_take|",
                0,
                "/mix_cb.hpp")
                && has_callback_evidence_row(
                    initial,
                    "|mix_cpp_install|",
                    "/b.cpp",
                    forwarded,
                    "|mix_cpp_take|",
                    0,
                    "/mix_cb.hpp"),
            "C and C++ forwarded rows keep resolved targets and header "
            "sites");

        append_file(tree / "mix_cb.hpp", "// touched mixed header\n");
        const cg::graph::IndexSummary rewritten = index_tree(tree, db_inc);
        cg::test::check(
            r,
            rewritten.mode == "incremental" && rewritten.failed == 0,
            "rewriting the mixed header re-indexes cleanly");
        const std::vector<EvidenceProbeRow> after_header =
            callback_evidence_rows(db_inc);
        cg::test::check(
            r,
            after_header.size() == 5
                && count_callback_evidence(
                       after_header,
                       "|mix_plain_install|",
                       "/a.c",
                       stored)
                       == 1
                && count_callback_evidence(
                       after_header,
                       "|mix_cpp_install|",
                       "/b.cpp",
                       forwarded)
                       == 1,
            "mixed header rewrite clears evidence by site file and re-emits "
            "rows for both readers");

        append_file(tree / "b.cpp", "int b_touched() { return 1; }\n");
        const cg::graph::IndexSummary edited = index_tree(tree, db_inc);
        cg::test::check(
            r,
            edited.mode == "incremental" && edited.failed == 0
                && edited.stale == 1,
            "editing the C++ reader reparses only that entry");
        const std::vector<EvidenceProbeRow> after_edit =
            callback_evidence_rows(db_inc);
        cg::test::check(
            r,
            after_edit.size() == 5
                && count_callback_evidence(
                       after_edit,
                       "|mix_plain_install|",
                       "/a.c",
                       stored)
                       == 1
                && has_callback_evidence_row(
                    after_edit,
                    "|mix_plain_forward|",
                    "/a.c",
                    forwarded,
                    "|mix_plain_take|",
                    0,
                    "/mix_cb.hpp")
                && db_symbol_in_file(
                    db_inc,
                    "mix_plain_install",
                    "/mix_cb.hpp"),
            "the C reader's evidence and shared symbol stay while another "
            "entry is replaced");

        write_mixed_callback_evidence_readers(tree, true, false, false);
        const cg::graph::IndexSummary dropped_cpp = index_tree(tree, db_inc);
        cg::test::check(
            r,
            dropped_cpp.mode == "incremental" && dropped_cpp.failed == 0,
            "dropping the C++ reader indexes cleanly");
        const std::vector<EvidenceProbeRow> after_drop_cpp =
            callback_evidence_rows(db_inc);
        cg::test::check(
            r,
            after_drop_cpp.size() == 2
                && count_callback_evidence(
                       after_drop_cpp,
                       "|mix_plain_install|",
                       "/a.c",
                       stored)
                       == 1
                && count_callback_evidence(
                       after_drop_cpp,
                       "|mix_plain_forward|",
                       "/a.c",
                       forwarded)
                       == 1
                && count_callback_evidence(
                       after_drop_cpp,
                       "|mix_plain_install|",
                       "/b.cpp",
                       stored)
                       == 0
                && !db_symbol_in_file(db_inc, "mix_cpp_install", "/mix_cb.hpp")
                && db_symbol_in_file(
                    db_inc,
                    "mix_plain_install",
                    "/mix_cb.hpp"),
            "dropping the C++ reader removes its rows and C++-only symbol "
            "while the C reader keeps the shared symbol");

        write_mixed_callback_evidence_readers(tree, false, false, false);
        const cg::graph::IndexSummary dropped_c = index_tree(tree, db_inc);
        cg::test::check(
            r,
            dropped_c.mode == "incremental" && dropped_c.failed == 0,
            "dropping the last reader indexes cleanly");
        cg::test::check(
            r,
            callback_evidence_rows(db_inc).empty()
                && !db_symbol_in_file(
                    db_inc,
                    "mix_plain_install",
                    "/mix_cb.hpp")
                && !db_symbol_in_file(db_inc, "mix_cpp_install", "/mix_cb.hpp"),
            "last reader leaving deletes the shared symbols and cascades "
            "the evidence rows");

        write_mixed_callback_evidence_readers(tree, true, false, true);
        write_mixed_callback_evidence_cdb(tree, {"a.c", "b.cpp", "c.cpp"});
        const cg::graph::IndexSummary revived = index_tree(tree, db_inc);
        cg::test::check(
            r,
            revived.mode == "incremental" && revived.failed == 0,
            "re-including the mixed header from new readers indexes cleanly");
        const std::vector<EvidenceProbeRow> rows_revived =
            callback_evidence_rows(db_inc);
        cg::test::check(
            r,
            rows_revived.size() == 5
                && db_symbol_in_file(db_inc, "mix_plain_install", "/mix_cb.hpp")
                && db_symbol_in_file(db_inc, "mix_cpp_install", "/mix_cb.hpp")
                && count_callback_evidence(
                       rows_revived,
                       "|mix_plain_install|",
                       "/a.c",
                       stored)
                       == 1
                && count_callback_evidence(
                       rows_revived,
                       "|mix_plain_install|",
                       "/c.cpp",
                       stored)
                       == 1
                && count_callback_evidence(
                       rows_revived,
                       "|mix_cpp_install|",
                       "/c.cpp",
                       forwarded)
                       == 1,
            "swept mixed-header symbols and evidence revive for new C and C++ "
            "readers");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_reference(r, base, tree, db_inc, "callback-mixed");
    }

    const cg::test::Registrar reg_callback_param_evidence_mixed_c_cxx{
        "incr.callback_param_evidence.mixed_c_cxx",
        &behavior_callback_param_evidence_mixed_c_cxx};

    // 与主文件清扫复活用例同族：头文件随唯一读者入库（条目带回调形参
    // 证据）→ 读者退役触发清扫（主文件行、头行与证据一起删）→ 同一主
    // 文件重新入列：行复活、证据重挂、提交零外键失败、票账无零票行。
    // 条目证据的 entry_id 指向主文件行，提交若沿用视图里的死编号，写
    // 贡献条目即整笔回滚，以异常形态显形。
    void behavior_swept_entry_with_callback_evidence_resurrects(R& r)
    {
        if (cg::clang::driver_info().driver.empty())
        {
            cg::test::check(
                r,
                true,
                "swept entry with callback evidence resurrection skipped: no "
                "clang driver");
            return;
        }
        const int            stored = db::callback_param_mode_stored;
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "sweep-resurrect-evidence"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "cb_hook.hpp",
            "#pragma once\n"
            "#include <functional>\n"
            "\n"
            "using Hook = std::function<void()>;\n"
            "\n"
            "inline Hook g_swept_slot;\n"
            "\n"
            "inline void install_swept_hook(Hook cb)\n"
            "{\n"
            "    g_swept_slot = std::move(cb);\n"
            "}\n");
        write_file(
            tree / "alpha.cpp",
            "#include \"cb_hook.hpp\"\n"
            "int alpha_anchor()\n"
            "{\n"
            "    install_swept_hook([] {});\n"
            "    return 0;\n"
            "}\n");
        write_file(tree / "beta.cpp", "int beta_run() { return 1; }\n");
        const fs::path db_inc = base / "inc.db";

        // 第一幕：alpha（唯一读者）+ beta 入库，条目证据挂在头文件站点。
        write_cdb_listing(tree, {"alpha.cpp", "beta.cpp"});
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "evidence sweep-resurrect baseline indexes full and clean");
        cg::test::check(
            r,
            count_callback_evidence(
                callback_evidence_rows(db_inc),
                "install_swept_hook",
                "/alpha.cpp",
                stored)
                == 1,
            "baseline stores the entry's callback parameter evidence under "
            "the header site");

        // 第二幕：alpha 退役——主文件行、头行与条目证据一起被清扫。
        write_cdb_listing(tree, {"beta.cpp"});
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0
                && callback_evidence_rows(db_inc).empty()
                && !db_has_file_suffix(db_inc, "/alpha.cpp")
                && !db_has_file_suffix(db_inc, "/cb_hook.hpp"),
            "retiring the only referencing entry sweeps the main file, the "
            "header and their evidence rows");

        // 第三幕：同一主文件重新入列——行复活、证据重挂、外键列全部指
        // 向活行。
        write_cdb_listing(tree, {"beta.cpp", "alpha.cpp"});
        bool                    commit_blew = false;
        cg::graph::IndexSummary third{};
        try
        {
            third = index_tree(tree, db_inc);
        }
        catch (...)
        {
            commit_blew = true;
        }
        cg::test::check(
            r,
            !commit_blew && third.mode == "incremental" && third.failed == 0,
            std::format(
                "swept main file with callback evidence commits cleanly "
                "(exception {}, mode {}, failed {})",
                commit_blew,
                third.mode,
                third.failed));
        const std::vector<EvidenceProbeRow> rows_revived =
            callback_evidence_rows(db_inc);
        cg::test::check(
            r,
            db_has_file_suffix(db_inc, "/cb_hook.hpp")
                && db_has_file_suffix(db_inc, "/alpha.cpp")
                && rows_revived.size() == 1
                && count_callback_evidence(
                       rows_revived,
                       "install_swept_hook",
                       "/alpha.cpp",
                       stored)
                       == 1
                && rows_revived.front().entry_file.ends_with("/alpha.cpp"),
            "swept main file resurrects and its entry re-records the "
            "callback evidence");

        // 第四幕：新主文件先入列占到更大的文件编号。alpha 在第一幕首个
        // 入列、编号最小，此后复活分配到的是新高位编号，与死编号必不相
        // 同——否则带死编号的旧写法可能蒙混过关。
        write_file(tree / "gamma.cpp", "int gamma_run() { return 2; }\n");
        write_cdb_listing(tree, {"beta.cpp", "alpha.cpp", "gamma.cpp"});
        const cg::graph::IndexSummary fourth = index_tree(tree, db_inc);
        cg::test::check(
            r,
            fourth.mode == "incremental" && fourth.failed == 0,
            "watermark main file indexes cleanly after resurrection");
        const db::FileId alive_id = db_file_id_of_suffix(db_inc, "/alpha.cpp");
        cg::test::check(
            r,
            alive_id > 0,
            "alpha file row is alive before the parse-time deletion");

        // 第五幕：带证据的主文件在重解析时被删行再复活。改写 alpha 使其
        // 陈旧重解析，注入接缝在提交开锁前删掉它的文件行——提交段按新
        // 编号重登记，证据与条目溯源指向复活后的编号，无外键失败。
        write_file(
            tree / "alpha.cpp",
            "#include \"cb_hook.hpp\"\n"
            "int alpha_anchor()\n"
            "{\n"
            "    install_swept_hook([] {});\n"
            "    return 0;\n"
            "}\n"
            "\n"
            "// resurrection probe line\n");
        write_cdb_listing(tree, {"beta.cpp", "alpha.cpp", "gamma.cpp"});
        bool                    fifth_blew = false;
        cg::graph::IndexSummary fifth{};
        {
            const cg::test::EnvScope victim{
                "CCG_TEST_INDEX_DELETE_BEFORE_COMMIT"};
            // 注入值按库内拼写取树内规范化路径：索引输入以相对树入库时，
            // 库内文件行键也是同一相对拼写，取绝对路径会匹配不上。
            victim.set(
                cg::util::norm_path((tree / "alpha.cpp").generic_string()));
            try
            {
                fifth = index_tree(tree, db_inc);
            }
            catch (...)
            {
                fifth_blew = true;
            }
        }
        const db::FileId revived_id =
            db_file_id_of_suffix(db_inc, "/alpha.cpp");
        const std::vector<EvidenceProbeRow> rows_after =
            callback_evidence_rows(db_inc);
        cg::test::check(
            r,
            !fifth_blew && fifth.mode == "incremental" && fifth.failed == 0,
            std::format(
                "parse-time deleted main file with callback evidence commits "
                "cleanly (exception {}, mode {}, failed {})",
                fifth_blew,
                fifth.mode,
                fifth.failed));
        cg::test::check(
            r,
            alive_id > 0 && revived_id > 0 && revived_id != alive_id,
            std::format(
                "re-registered main file row changes its id (before {}, "
                "after {})",
                alive_id,
                revived_id));
        cg::test::check(
            r,
            db_has_file_suffix(db_inc, "/alpha.cpp")
                && count_callback_evidence(
                       rows_after,
                       "install_swept_hook",
                       "/alpha.cpp",
                       stored)
                       == 1
                && rows_after.front().entry_file.ends_with("/alpha.cpp"),
            "callback evidence re-records under the resurrected main file "
            "entry");
        check_no_zero_vote_rows(r, db_inc);
    }

    const cg::test::Registrar reg_callback_param_evidence_swept_resurrect{
        "incr.callback_param_evidence.swept_resurrect",
        &behavior_swept_entry_with_callback_evidence_resurrects};

    // ---------------------------------------------------- 覆盖末日对账
    //
    // 两条覆盖末日对账用例的共用语料与基线：hdr.h 的 pick 包在
    // #ifdef WITH_PICK 里，两个形态的参数类型不同（是真正不同的两个
    // 函数，键只差签名哈希后缀）；a.c 是编译数据库第一项、自定义
    // WITH_PICK，是 int 形那一行的发射者；b.cpp 与 c.cpp 不定义它，经
    // tmpl.h 的模板 create_primitive 以依赖实参调用 pick。全量批里按
    // 名字面的票两条都沾：int 形那行带 a.c 的发射票加两个 C++ 条目的
    // 按名字面票、long 形那行带两个发射票，两行的票数形状是 {2, 3}。

    constexpr std::string_view pick_key_prefix =
        "function||pick|<tree>/hdr.h|p";
    constexpr std::string_view pick_caller_prefix =
        "method|Writer|create_primitive|<tree>/tmpl.h|p";

    /** @brief 覆盖末日对账用例的共用语料：建树，宏开关决定 pick 拼写。 */
    void write_pick_corpus(const fs::path& tree)
    {
        fs::create_directories(tree);
        write_file(
            tree / "hdr.h",
            "#pragma once\n"
            "#ifdef WITH_PICK\n"
            "static inline int pick(void* doc, int val)\n"
            "{\n"
            "    (void)doc;\n"
            "    return val;\n"
            "}\n"
            "#else\n"
            "static inline int pick(void* doc, long val)\n"
            "{\n"
            "    (void)doc;\n"
            "    return (int)val;\n"
            "}\n"
            "#endif\n");
        write_file(
            tree / "tmpl.h",
            "#pragma once\n"
            "#include \"hdr.h\"\n"
            "int pick(void* doc, int val);\n"
            "struct Writer\n"
            "{\n"
            "    int create_primitive(int v) noexcept\n"
            "    {\n"
            "        return pick(nullptr, v);\n"
            "    }\n"
            "};\n");
        write_file(
            tree / "a.c",
            "#define WITH_PICK 1\n"
            "#include \"hdr.h\"\n"
            "int use_in_c(void) { return pick(0, 1); }\n");
        const std::string cpp_body =
            "#include \"tmpl.h\"\n"
            "int use_in_cpp() { Writer w; return w.create_primitive(1); }\n";
        write_file(tree / "b.cpp", cpp_body);
        write_file(tree / "c.cpp", cpp_body);
        write_file(
            tree / "compile_commands.json",
            "[\n"
            "  {\"directory\": \".\", \"file\": \"a.c\", \"command\": "
            "\"cc -I . -c a.c -o a.o\"},\n"
            "  {\"directory\": \".\", \"file\": \"b.cpp\", \"command\": "
            "\"c++ -std=c++23 -I . -c b.cpp -o b.o\"},\n"
            "  {\"directory\": \".\", \"file\": \"c.cpp\", \"command\": "
            "\"c++ -std=c++23 -I . -c c.cpp -o c.o\"}]\n");
    }

    /**
     * @brief 覆盖末日对账用例的基线：全量索引加语料前提校验。
     *
     * @internal 前提破了，两条用例后面的红绿都失真：全量无失败、pick
     *           两行共存、模板调用方一行、票数形状 {2, 3}。
     */
    void index_pick_corpus_baseline(
        R&               r,
        const fs::path&  tree,
        const fs::path&  db_inc,
        std::string_view label)
    {
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            std::format("[{}] baseline indexes full and clean", label));
        cg::test::check(
            r,
            count_symbols_with_key_prefix(db_inc, tree, pick_key_prefix) == 2,
            std::format("[{}] baseline holds both spellings of pick", label));
        cg::test::check(
            r,
            count_symbols_with_key_prefix(db_inc, tree, pick_caller_prefix)
                == 1,
            std::format("[{}] baseline holds the template caller row", label));
        std::vector<std::size_t> counts = std::ranges::to<std::vector>(
            vote_counts_by_key(db_inc, tree, pick_key_prefix)
            | std::views::values);
        std::ranges::sort(counts);
        cg::test::check(
            r,
            counts == std::vector<std::size_t>{2, 3},
            std::format("[{}] baseline vote shape is {{2, 3}}", label));
    }

    /**
     * @brief 断言增量库与全量参照的 pick 票数投影相同。
     *
     * @internal 投影口径见 vote_counts_by_key；两库各取一次投影再比较，
     *           失败消息随用例步骤经 `what` 传入。
     */
    void check_pick_votes_with_reference(
        R&                   r,
        const fs::path&      db_inc,
        const fs::path&      tree,
        const FullReference& ref,
        std::string_view     what)
    {
        cg::test::check(
            r,
            vote_counts_by_key(db_inc, tree, pick_key_prefix)
                == vote_counts_by_key(ref.db, ref.tree, pick_key_prefix),
            what);
    }

    /**
     * @brief 断言增量库与全量参照的模板调用落点投影相同。
     *
     * @internal 投影口径见 calls_target_keys；边目标按剥后键比对——边
     *           的目标编号在两个库里分配不同，键才是跨库稳定的身份。
     */
    void check_pick_calls_with_reference(
        R&                   r,
        const fs::path&      db_inc,
        const fs::path&      tree,
        const FullReference& ref,
        std::string_view     what)
    {
        cg::test::check(
            r,
            calls_target_keys(db_inc, tree, pick_caller_prefix)
                == calls_target_keys(ref.db, ref.tree, pick_caller_prefix),
            what);
    }

    // 覆盖末日对账两档口径的两条等价用例（语料与基线见上方共用的
    // write_pick_corpus / index_pick_corpus_baseline）。
    //
    // 用例甲（部分重读不得冤判）：只改 b.cpp 与 c.cpp 时，hdr.h 仍在
    // 新提取并集的对账域里，但缺席的 int 形键的发射者 a.c 不在批内—
    // —缺席是伪前提，不得判死（修前：行被冤判退役，按名字面的调用
    // 改投 long 形那行，票账偏离全量）。第二步只比票（两行的票数与
    // 全量参照相同）；第三步再改 tmpl.h（它的两个观察者都重解析，a.c
    // 仍不在批内），靠调用边（重发的站点边落点不动）。
    //
    // 用例乙（发射者真离开时真死照判，钉住对账域不能收窄）：第二步
    // 让 a.c 撤掉宏与调用、tmpl.h 连同两个观察者一起重解析——int 形
    // 那一行的投票条目全在本批且都不再发射它，必须判死，按名字面的
    // 调用边落到 long 形那一行。修前修后都必须绿。
    void equiv_partial_reread_no_false_death(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "reconcile-partial"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        write_pick_corpus(tree);
        const fs::path db_inc = base / "inc.db";
        index_pick_corpus_baseline(r, tree, db_inc, "reconcile-partial");

        // 第二步：只改两个 C++ 条目（各追加一行注释）——hdr.h 的观察者
        // 没全在批内，int 形那行的发射者不重解析。
        append_file(tree / "b.cpp", "// partial: re-parse b.cpp only\n");
        append_file(tree / "c.cpp", "// partial: re-parse c.cpp only\n");
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0,
            "reconcile-partial C++-only edit run is incremental and clean");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_reference_with(
            r,
            base,
            tree,
            db_inc,
            "reconcile-partial-2",
            "partial-ref-2",
            [&](const FullReference& ref)
            {
                check_pick_votes_with_reference(
                    r,
                    db_inc,
                    tree,
                    ref,
                    "reconcile-partial step-2 pick votes match the full "
                    "reference");
            });

        // 第三步：改 tmpl.h——两个观察者都重解析、a.c 仍不在批内。修前：
        // 第二步里被冤判退役的那行让重发的站点边换落点；修后：落点不动。
        append_file(
            tree / "tmpl.h",
            "// partial: re-parse tmpl.h so both observers re-parse\n");
        const cg::graph::IndexSummary third = index_tree(tree, db_inc);
        cg::test::check(
            r,
            third.mode == "incremental" && third.failed == 0,
            "reconcile-partial site-file edit run is incremental and clean");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_reference_with(
            r,
            base,
            tree,
            db_inc,
            "reconcile-partial-3",
            "partial-ref-3",
            [&](const FullReference& ref)
            {
                check_pick_votes_with_reference(
                    r,
                    db_inc,
                    tree,
                    ref,
                    "reconcile-partial step-3 pick votes match the full "
                    "reference");
                check_pick_calls_with_reference(
                    r,
                    db_inc,
                    tree,
                    ref,
                    "reconcile-partial step-3 dependent-call target matches "
                    "the full reference");
            });
    }

    void equiv_emitter_leaving_true_death(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "reconcile-truedeath"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        write_pick_corpus(tree);
        const fs::path db_inc = base / "inc.db";
        index_pick_corpus_baseline(r, tree, db_inc, "reconcile-truedeath");

        // 第二步：a.c 撤掉宏与调用，tmpl.h 连同两个观察者一起重解析——
        // int 形那一行的投票条目（a.c 加上按名字找到它的 b/c）全在本批
        // 且都不再发射它，缺席是死亡证据，行必须死。
        write_file(
            tree / "a.c",
            "#include \"hdr.h\"\n"
            "int use_in_c(void) { return 0; }\n");
        append_file(tree / "b.cpp", "// true-death: re-parse b.cpp\n");
        append_file(tree / "c.cpp", "// true-death: re-parse c.cpp\n");
        append_file(
            tree / "tmpl.h",
            "// true-death: re-parse tmpl.h so both observers re-parse\n");
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0,
            "reconcile-truedeath edit run is incremental and clean");
        cg::test::check(
            r,
            count_symbols_with_key_prefix(db_inc, tree, pick_key_prefix) == 1,
            "reconcile-truedeath leaves exactly the long spelling alive");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_reference_with(
            r,
            base,
            tree,
            db_inc,
            "reconcile-truedeath",
            "truedeath-ref",
            [&](const FullReference& ref)
            {
                check_pick_calls_with_reference(
                    r,
                    db_inc,
                    tree,
                    ref,
                    "reconcile-truedeath dependent-call target matches the "
                    "full reference");
            });
    }

    /**
     * @brief 出局翻译单元的真死类继承了只在第二遍才解析的读者发射的活基类。
     *
     * @internal 离开编译数据库的翻译单元 x.cpp 定义了继承自 hdr.h::B 的类 D，
     *           同批只改看不到 B 的 b.cpp，看得到 B 的 a.cpp 要等第二遍才解
     *           析；对账不得因 hdr.h 顺着前向闭包进入重写集就把活基类 B 误
     *           判死亡并放进删除名单，否则提交段删行后给 a.cpp 落票会触发外
     *           键约束失败。
     */
    void equiv_leaving_tu_base_emitted_in_pass2(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "leaving-tu-pass2-base"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "hdr.h",
            "#ifndef HDR_H\n"
            "#define HDR_H\n"
            "inline int shared(int x) { return x + 2; }\n"
            "#ifdef WITH_B\n"
            "class B\n"
            "{\n"
            "public:\n"
            "    int f() const { return 7; }\n"
            "};\n"
            "#endif\n"
            "#endif\n");
        write_file(
            tree / "a.cpp",
            "#define WITH_B 1\n"
            "#include \"hdr.h\"\n"
            "B g_b;\n"
            "int use_a() { return g_b.f() + shared(1); }\n");
        write_file(
            tree / "b.cpp",
            "#include \"hdr.h\"\n"
            "int use_b() { return shared(20); }\n");
        write_file(
            tree / "x.cpp",
            "#define WITH_B 1\n"
            "#include \"hdr.h\"\n"
            "class D : public B\n"
            "{\n"
            "public:\n"
            "    int g() const { return f() + 1; }\n"
            "};\n"
            "int use_x()\n"
            "{\n"
            "    D d;\n"
            "    return d.g() + shared(1);\n"
            "}\n");
        const fs::path cdb = tree / "compile_commands.json";
        write_file(
            cdb,
            "[\n"
            "  {\"directory\": \".\", \"file\": \"a.cpp\", \"command\": "
            "\"c++ -std=c++23 -I . -c a.cpp -o a.o\"},\n"
            "  {\"directory\": \".\", \"file\": \"b.cpp\", \"command\": "
            "\"c++ -std=c++23 -I . -c b.cpp -o b.o\"},\n"
            "  {\"directory\": \".\", \"file\": \"x.cpp\", \"command\": "
            "\"c++ -std=c++23 -I . -c x.cpp -o x.o\"}\n]");

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "leaving-tu-pass2-base baseline indexes full and clean");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "record||B|<tree>")
                && vote_corpus_has_symbol(db_inc, tree, "record||D|<tree>"),
            "leaving-tu-pass2-base baseline holds both B and D");
        check_no_zero_vote_rows(r, db_inc);

        // 让 x.cpp 离开编译数据库（D 真死），同批只改看不到 B 的 b.cpp，
        // 看得到 B 的 a.cpp 留到第二遍解析。
        write_file(cdb, drop_db_entry(read_file(cdb), "x.cpp"));
        append_file(tree / "b.cpp", "\nint use_b2() { return shared(21); }\n");
        cg::graph::IndexSummary second;
        try
        {
            second = index_tree(tree, db_inc);
        }
        catch (const std::exception& e)
        {
            cg::test::check(
                r,
                false,
                std::format(
                    "leaving-tu-pass2-base incremental run threw: {}",
                    e.what()));
            return;
        }
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0,
            "leaving-tu-pass2-base incremental run succeeds without FK error");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "record||B|<tree>")
                && !vote_corpus_has_symbol(db_inc, tree, "record||D|<tree>"),
            "leaving-tu-pass2-base keeps live base B and removes dead D");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_reference(r, base, tree, db_inc, "leaving-tu-pass2-base");
    }

    /**
     * @brief 多条目主文件里真死的类继承了另一条条目独有的活基类。
     *
     * @internal 同一主文件按带宏与不带宏两套编译参数各建一条编译条目；删
     *           掉派生类 DeadDerived 后，另一条不带宏的条目看不到活基类
     *           LiveBase，对账必须按该主文件全部成功条目的并集判定，不得
     *           按单条条目比对把活基类误判死亡并放进删除名单，否则提交段
     *           删行后给带宏条目落票会触发外键约束失败。
     */
    void equiv_multi_entry_dead_derived_live_base(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "multi-entry-live-base"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "main.cpp",
            "#ifdef WITH_MACRO\n"
            "struct LiveBase\n"
            "{\n"
            "    int live_member() const { return 1; }\n"
            "};\n"
            "struct DeadDerived : LiveBase\n"
            "{\n"
            "    int dead_member() const { return 2; }\n"
            "};\n"
            "#endif\n\n"
            "int main()\n"
            "{\n"
            "#ifdef WITH_MACRO\n"
            "    DeadDerived d;\n"
            "    return d.live_member() + d.dead_member();\n"
            "#else\n"
            "    return 0;\n"
            "#endif\n"
            "}\n");
        write_file(
            tree / "compile_commands.json",
            "[\n"
            "  {\"directory\": \".\", \"file\": \"main.cpp\", \"command\": "
            "\"c++ -std=c++23 -DWITH_MACRO -c main.cpp -o main_macro.o\"},\n"
            "  {\"directory\": \".\", \"file\": \"main.cpp\", \"command\": "
            "\"c++ -std=c++23 -c main.cpp -o main_plain.o\"}\n]");

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "multi-entry-live-base baseline indexes full and clean");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "record||LiveBase|<tree>")
                && vote_corpus_has_symbol(
                    db_inc,
                    tree,
                    "record||DeadDerived|<tree>"),
            "multi-entry-live-base baseline holds both LiveBase and "
            "DeadDerived");
        check_no_zero_vote_rows(r, db_inc);

        // 删掉 DeadDerived，保留只在带宏条目可见的 LiveBase。
        write_file(
            tree / "main.cpp",
            "#ifdef WITH_MACRO\n"
            "struct LiveBase\n"
            "{\n"
            "    int live_member() const { return 1; }\n"
            "};\n"
            "#endif\n\n"
            "int main()\n"
            "{\n"
            "#ifdef WITH_MACRO\n"
            "    LiveBase b;\n"
            "    return b.live_member();\n"
            "#else\n"
            "    return 0;\n"
            "#endif\n"
            "}\n");
        cg::graph::IndexSummary second;
        try
        {
            second = index_tree(tree, db_inc);
        }
        catch (const std::exception& e)
        {
            cg::test::check(
                r,
                false,
                std::format(
                    "multi-entry-live-base incremental run threw: {}",
                    e.what()));
            return;
        }
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0,
            "multi-entry-live-base incremental run succeeds without FK error");
        cg::test::check(
            r,
            vote_corpus_has_symbol(db_inc, tree, "record||LiveBase|<tree>")
                && !vote_corpus_has_symbol(
                    db_inc,
                    tree,
                    "record||DeadDerived|<tree>"),
            "multi-entry-live-base keeps LiveBase and removes DeadDerived");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_reference(r, base, tree, db_inc, "multi-entry-live-base");
    }

    // 同样的清除但死类完全内联在头文件里：类的方法符号于是属于
    // 非 main 文件，其陈旧只能经存储层的头文件重写覆盖清除进入运
    // 行。移除内联类后增量库必须与全量重建行行相同，解析范围保持
    // 在包含闭包（重解析数恰为 2）。
    void equiv_dead_same_name_class_removed_in_header(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "dead-class-removed-hdr"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);

        // 基线重塑：把 StaleStrategy 的定义从 main
        // 挪进头文件（类内），死类的符号于是住在
        // 非 main 文件。这些体就是下方 momentum.cpp 失去的。
        constexpr std::string_view inline_class_decl =
            "// DEAD CLASS: an abandoned mean-reversion experiment; nothing "
            "instantiates\n// it and nothing calls its methods.\nclass "
            "StaleStrategy : public StrategyBase<StaleStrategy> {\npublic:\n"
            "    explicit StaleStrategy(int window)\n        : "
            "StrategyBase<StaleStrategy>(window)\n    {\n    }\n\n    void "
            "on_tick(core::Price px) override\n    {\n        // DEAD CODE: "
            "never runs.\n        (void)px;\n    }\n\n    core::Price "
            "blend(core::Price raw, core::Price decay) const\n    {\n        "
            "return raw * decay;\n    }\n\n    core::Price decay() const\n    "
            "{\n        return 0.5;\n    }\n\n    std::string base_name() "
            "const\n    {\n        return \"stale\";\n    }\n};\n\n";
        bool shaped = true;
        {
            const fs::path    hpp = tree / "strategy" / "momentum.hpp";
            std::string       text = read_file(hpp);
            const std::size_t at = text.find(stale_class_decl);
            cg::test::check(
                r,
                at != std::string::npos,
                "dead-class-removed-hdr declaration block found");
            shaped = at != std::string::npos;
            if (shaped)
            {
                write_file(
                    hpp,
                    text.replace(
                        at,
                        stale_class_decl.size(),
                        inline_class_decl));
            }
        }
        if (shaped)
        {
            const fs::path    cpp = tree / "strategy" / "momentum.cpp";
            std::string       text = read_file(cpp);
            const std::size_t at = text.find(stale_class_defs);
            cg::test::check(
                r,
                at != std::string::npos,
                "dead-class-removed-hdr definition block found");
            shaped = at != std::string::npos;
            if (shaped)
            {
                write_file(cpp, text.replace(at, stale_class_defs.size(), ""));
            }
        }
        if (!shaped)
        {
            return;
        }

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "dead-class-removed-hdr baseline indexes full and clean");

        // 只从头文件移除内联死类：改动的
        // 头文件被两个主文件包含，解析范围
        // 就是它的包含闭包（重解析数恰为 2）；
        // 清除不扩大解析范围。
        {
            const fs::path    hpp = tree / "strategy" / "momentum.hpp";
            std::string       text = read_file(hpp);
            const std::size_t at = text.find("// DEAD CLASS");
            const std::size_t end = at == std::string::npos
                                        ? std::string::npos
                                        : text.find("};", at);
            cg::test::check(
                r,
                end != std::string::npos,
                "dead-class-removed-hdr inline block found");
            shaped = end != std::string::npos;
            if (shaped)
            {
                write_file(hpp, text.substr(0, at) + text.substr(end + 2));
            }
        }
        if (!shaped)
        {
            return;
        }
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0
                && second.stale == 2,
            std::format(
                "dead-class-removed-hdr keeps the parse scope at the include "
                "closure (stale {}, want 2; the former full-coverage "
                "escalation reparse is deleted)",
                second.stale));

        compare_full_reference(r, base, tree, db_inc, "dead-class-removed-hdr");
    }

    /// 虚派发边总数。
    [[nodiscard]]
    auto virtual_dispatch_count(db::GraphStore& store) -> std::int64_t
    {
        const db::Stats st = db::stats(store);
        return st.edges_by_type[static_cast<std::size_t>(
            db::EdgeType::VirtualDispatch)];
    }

    /// 候选串带接收者收窄披露的调用点数。
    [[nodiscard]]
    auto narrowed_site_count(db::GraphStore& store) -> std::int64_t
    {
        std::int64_t hit = 0;
        for (const db::CallSiteRow& cs : db::all_call_sites(store))
        {
            hit += cs.candidates.find("receiver_scope_narrowed")
                           != std::string::npos
                       ? 1
                       : 0;
        }
        return hit;
    }

    // 干跑 purgedFiles 对已提交孤儿清扫：被弃头文件（只被 main.cpp 包含）被真实
    // 运行清扫；计划过去只数被删集合并报 0。
    void fp_dry_run_purged_matches(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "dry-purged"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path db_file = base / "ccg.db";
        (void)index_tree(tree, db_file);

        // 弃 core/vec.hpp：删掉它的 include 与 main.cpp 里每个使用。
        const fs::path victim = tree / "main.cpp";
        std::string    text = read_file(victim);
        replace_anchor(
            r,
            "dry-purged anchor found",
            text,
            "#include \"core/vec.hpp\"\n",
            "");
        replace_anchor(
            r,
            "dry-purged anchor found",
            text,
            "    const core::Vec3 up{1.0, 2.0, 3.0};\n",
            "");
        replace_anchor(
            r,
            "dry-purged anchor found",
            text,
            "    const core::Vec3 blended = up.scaled(2.0) + up * 0.5 + 0.25 * up;\n",
            "");
        replace_anchor(
            r,
            "dry-purged anchor found",
            text,
            "return (ticks > 0 && blended.length() > 0.0 && st.levels > 0) ? 0 : 1;",
            "return (ticks > 0 && st.levels > 0) ? 0 : 1;");
        write_file(victim, text);

        const cg::graph::IndexSummary plan =
            index_tree(tree, db_file, {.dry_run = true});
        const cg::graph::IndexSummary real = index_tree(tree, db_file);
        bool                          vec_gone = true;
        {
            db::GraphStore store{db_file.string()};
            for (const db::FileRow& fr : db::all_files(store))
            {
                if (fr.path.ends_with("core/vec.hpp"))
                {
                    vec_gone = false;
                }
            }
        }
        cg::test::check(
            r,
            real.failed == 0 && real.purged_files == 1 && plan.stale >= 1
                && vec_gone,
            std::format(
                "real orphan sweep reports the abandoned header (real purged {}, "
                "failed {}, vec.hpp swept: {}); the dry plan still names the "
                "stale TUs ({}). The plan's purged estimate is link-graph-only "
                "(a true dry run never parses, so include changes surface next "
                "run - plan said {})",
                real.purged_files,
                real.failed,
                vec_gone,
                plan.stale,
                plan.purged_files));
    }

    // 先前已索引的 main 从磁盘消失：行保持 Failed 且必须丢掉其陈旧内容哈希——
    // 同一树的从零全量运行从未哈希过缺失文件
    // （规范化比较状态与哈希，终局闸门两个都钉）。
    void fp_missing_main_content_hash(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "missing-hash"};
        const fs::path& base = scratch.base;
        std::error_code ec;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const std::string order = cg::util::norm_path(
            (tree / "market" / "order.cpp").generic_string());
        const fs::path db_file = base / "ccg.db";
        (void)index_tree(tree, db_file);
        {
            db::GraphStore store{db_file.string()};
            const auto     row = store.find_file(order);
            cg::test::check(
                r,
                row.has_value() && row->content_hash.has_value(),
                "indexed main carries a content hash before going "
                "missing");
        }

        fs::remove(tree / "market" / "order.cpp", ec);
        const cg::graph::IndexSummary gone = index_tree(tree, db_file);
        cg::test::check(
            r,
            gone.failed == 1,
            std::format(
                "missing-main run fails exactly that TU "
                "(failed {})",
                gone.failed));
        {
            db::GraphStore store{db_file.string()};
            const auto     row = store.find_file(order);
            cg::test::check(
                r,
                row.has_value() && row->status == cg::util::ParseStatus::Failed
                    && !row->content_hash.has_value(),
                "missing main row is Failed with a cleared content "
                "hash");
        }

        // 参照树仍含被删 TU（合法失败），保留显式尾（同 missing-entry）。
        {
            const fs::path tree2 = base / "tree-full";
            copy_tree(tree, tree2);
            const fs::path db_full = base / "full.db";
            (void)index_tree(tree2, db_full);
            expect_equal(
                r,
                db_file,
                db_full,
                "missing-hash",
                cg::util::norm_path(tree.generic_string()),
                cg::util::norm_path(tree2.generic_string()));
        }
    }

    // 单个编译数据库内大小写不一致的拼写：-I 旗标拼的树根与 file/directory
    // 字段大小写不同。两者在大小写不敏感文件系统上
    // 解析到同一目录，修复前经 -I 拼写抵达的每个
    // 头文件都复制其整个子图（258 符号 / 每个 lerp
    // 重载两次）。提取现在把拼写折叠到磁盘大小写，
    // 一次全量索引对每个文件只见一次。全程
    // 绝对路径，即真实 CLI 运行所在的拼写体制。
    /// 以树的 compile_commands.json 为输入直跑一次索引（真实 CLI 形态）。
    [[nodiscard]]
    auto index_with_cdb(const fs::path& tree, const fs::path& db_file)
        -> cg::graph::IndexSummary
    {
        const std::string cdb =
            (tree / "compile_commands.json").generic_string();
        const auto              commands = cg::clang::load(cdb, {});
        db::GraphStore          store{db_file.string()};
        cg::graph::IndexOptions opt;
        opt.roots = {cg::util::norm_path(tree.generic_string())};
        opt.progress = false;
        opt.compile_db_path = cdb;
        opt.db_path = db_file.string();
        cg::graph::Indexer indexer{store, std::move(opt)};
        return indexer.run(commands);
    }

    void equiv_include_case_consistency(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "include-case"};
        const fs::path& base = scratch.base;
        std::error_code ec;
        const fs::path  tree = fs::absolute(base / "tree");
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);

        // 原始树直接全量索引的参照计数。
        std::int64_t want_symbols = 0;
        {
            const cg::graph::IndexSummary ref =
                index_with_cdb(tree, base / "ref.db");
            want_symbols = ref.symbols;
        }

        // 把每条的 -I "." 重拼成末段大写的树根
        // ——同一目录的另一种拼写。
        std::string       upper = tree.generic_string();
        const std::size_t last = upper.find_last_of('/');
        for (std::size_t i = last + 1; i < upper.size(); ++i)
        {
            upper[i] = static_cast<char>(
                std::toupper(static_cast<unsigned char>(upper[i])));
        }
        if (!fs::equivalent(tree, fs::path{upper}, ec))
        {
            cg::test::check(
                r,
                true,
                "include-case needs a case-insensitive filesystem; "
                "skipped on this platform");
            return;
        }
        ec.clear();
        const fs::path cdb = tree / "compile_commands.json";
        std::string    text = read_file(cdb);
        cg::test::check(
            r,
            text.find("-I . ") != std::string::npos,
            "include-case cdb anchor found");
        while (text.find("-I . ") != std::string::npos)
        {
            text.replace(text.find("-I . "), 4, "-I " + upper);
        }
        write_file(cdb, text);

        const fs::path                db_file = base / "ccg.db";
        const cg::graph::IndexSummary sum = index_with_cdb(tree, db_file);
        cg::test::check(
            r,
            sum.failed == 0,
            std::format("odd-case -I index is clean (failed {})", sum.failed));
        std::int64_t fold_dup_keys = 0;
        int          lerp_rows = 0;
        {
            db::GraphStore             store{db_file.string()};
            std::map<std::string, int> by_fold;
            for (const db::FullSymbolRow& s : db::all_symbol_rows(store))
            {
                ++by_fold[fold_ascii(s.unique_key)];
            }
            for (const auto& [key, n] : by_fold)
            {
                if (n > 1)
                {
                    ++fold_dup_keys;
                }
            }
            lerp_rows = static_cast<int>(
                db::find_symbols(store, "lerp", {}).matches.size());
        }
        cg::test::check(
            r,
            sum.symbols == want_symbols && fold_dup_keys == 0 && lerp_rows == 3
                && folded_duplicate_count(db_file) == 0,
            std::format(
                "one identity per file under mixed-case -I "
                "(symbols {}, want {}, fold-dup keys {}, "
                "lerp overloads {})",
                sum.symbols,
                want_symbols,
                fold_dup_keys,
                lerp_rows));
    }

    // `ccg update` 种子等价：外部播种的增量运行
    // （IndexOptions::seed_files——实时命令的外部脏集
    // 通道）必须等于同一树状态的从零全量
    // 重索引，包括 stat 快路径看不见的保 mtime
    // 编辑（信号来自种子而非 stat）、播种共享头
    // （闭包传播到每个包含者）、播种未变文件
    // （相同行的幂等重写）与未跟踪种子（完全
    // 无效果）。
    [[nodiscard]]
    auto update_tree(
        const fs::path&                 tree,
        const fs::path&                 db_file,
        const std::vector<std::string>& seeds,
        bool force = false) -> cg::graph::IndexSummary
    {
        const std::string       cdb = (tree / "compile_commands.json").string();
        const auto              commands = cg::clang::load(cdb, {});
        db::GraphStore          store{db_file.string()};
        cg::graph::IndexOptions opt;
        opt.roots = {cg::util::norm_path(tree.generic_string())};
        opt.force = force;
        opt.progress = false;
        opt.compile_db_path = cdb;
        opt.db_path = db_file.string();
        opt.seed_files = seeds;
        cg::graph::Indexer indexer{store, std::move(opt)};
        return indexer.run(commands);
    }

    void equiv_update_seed(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "update-seed"};
        const fs::path& base = scratch.base;
        std::error_code ec;

        // ---- 播种 MAIN，保 mtime 等长编辑 --------------------------------
        const fs::path tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path db_file = base / "ccg.db";
        (void)index_tree(tree, db_file);

        const fs::path victim = tree / "main.cpp";
        mtime_blind_edit(r, victim, "cross-file call chain", "seed victim");

        const std::string seed =
            cg::util::norm_path(victim.lexically_normal().generic_string());
        const cg::graph::IndexSummary seeded =
            update_tree(tree, db_file, {seed});
        cg::test::check(
            r,
            seeded.stale >= 1 && seeded.failed == 0,
            std::format(
                "seeded run re-parses the mtime-preserving "
                "main edit (stale {}, failed {})",
                seeded.stale,
                seeded.failed));
        cg::test::check(
            r,
            seeded.mode == "incremental",
            "seeded run stays incremental");

        // ---- 播种共享 HEADER，保 mtime ------------------------------------
        const fs::path tree3 = base / "tree-hdr";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree3);
        const fs::path db_hdr = base / "hdr.db";
        (void)index_tree(tree3, db_hdr);
        const fs::path header = tree3 / "core" / "vec.hpp";
        const auto     saved_hmtime = fs::last_write_time(header, ec);
        // 追加一个可解析的内联辅助（治愈测试形态），然后还原
        // mtime：stat 快路径必须保持盲，而种子迫使
        // 每个包含者重解析。
        append_file(
            header,
            "\nnamespace incr_seed {\ninline double seed_marker(const "
            "core::Vec3& v)\n{\n    return v.length();\n}\n}  // "
            "namespace incr_seed\n");
        fs::last_write_time(header, saved_hmtime, ec);
        const std::string hseed =
            cg::util::norm_path(header.lexically_normal().generic_string());
        const cg::graph::IndexSummary hsum =
            update_tree(tree3, db_hdr, {hseed});
        cg::test::check(
            r,
            hsum.stale >= 1 && hsum.failed == 0,
            std::format(
                "seeded header re-parses its includers "
                "(stale {}, failed {})",
                hsum.stale,
                hsum.failed));
        const fs::path tree4 = base / "tree-hdr-full";
        copy_tree(tree3, tree4);
        const fs::path db_hdr_full = base / "hdr-full.db";
        (void)index_tree(tree4, db_hdr_full, {.force = true});
        expect_equal(
            r,
            db_hdr,
            db_hdr_full,
            "update-seed-header",
            cg::util::norm_path(tree3.generic_string()),
            cg::util::norm_path(tree4.generic_string()));

        // 全量参照行供下方幂等/未跟踪两段复用（非一次性尾，不走助手）。
        const fs::path tree2 = base / "tree-full";
        copy_tree(tree, tree2);
        const fs::path db_full = base / "full.db";
        (void)index_tree(tree2, db_full, {.force = true});
        expect_equal(
            r,
            db_file,
            db_full,
            "update-seed-main",
            cg::util::norm_path(tree.generic_string()),
            cg::util::norm_path(tree2.generic_string()));

        // ---- 幂等：播种未变文件重写相同的行 ------------------------------
        const cg::graph::IndexSummary idem = update_tree(tree, db_file, {seed});
        cg::test::check(
            r,
            idem.failed == 0,
            std::format(
                "idempotent re-seed succeeds (failed {})",
                idem.failed));
        expect_equal(
            r,
            db_file,
            db_full,
            "update-seed-idempotent",
            cg::util::norm_path(tree.generic_string()),
            cg::util::norm_path(tree2.generic_string()));

        // ---- 未跟踪种子：无被跟踪者命中，无变化 --------------------------
        const cg::graph::IndexSummary ghost = update_tree(
            tree,
            db_file,
            {cg::util::norm_path((tree / "not-a-file.cpp")
                                     .lexically_normal()
                                     .generic_string())});
        cg::test::check(
            r,
            ghost.stale == 0 && ghost.failed == 0,
            std::format(
                "untracked seed changes nothing (stale {}, "
                "failed {})",
                ghost.stale,
                ghost.failed));
        expect_equal(
            r,
            db_file,
            db_full,
            "update-seed-untracked",
            cg::util::norm_path(tree.generic_string()),
            cg::util::norm_path(tree2.generic_string()));
    }

    const cg::test::Registrar reg_body{"incr.equiv.body", &equiv_body_edit};
    const cg::test::Registrar reg_hdr{
        "incr.equiv.shared_header",
        &equiv_shared_header};
    const cg::test::Registrar reg_add{"incr.equiv.add_file", &equiv_add_file};
    const cg::test::Registrar reg_del{
        "incr.equiv.delete_file",
        &equiv_delete_file};
    const cg::test::Registrar reg_drop{
        "incr.equiv.drop_entry_keep_file",
        &equiv_drop_entry_keep_file};
    const cg::test::Registrar reg_rename{"incr.equiv.rename", &equiv_rename};
    const cg::test::Registrar reg_mainedge{
        "incr.equiv.main_body_edge",
        &equiv_main_body_edge};
    const cg::test::Registrar reg_maininc{
        "incr.equiv.main_include_add",
        &equiv_main_include_add};
    const cg::test::Registrar reg_heal{
        "incr.equiv.break_heal_edit",
        &equiv_break_heal_edit};
    const cg::test::Registrar reg_touch{"incr.fp.touch_only", &fp_touch_only};
    const cg::test::Registrar reg_paranoid{
        "incr.fp.paranoid",
        &fp_paranoid_mtime_preserving};
    const cg::test::Registrar reg_digest{
        "incr.fp.command_digest",
        &fp_command_digest};
    const cg::test::Registrar reg_dedup{
        "incr.fp.duplicate_tu_dedup",
        &fp_duplicate_tu_dedup};
    const cg::test::Registrar reg_divergent{
        "incr.fp.divergent_duplicates",
        &fp_divergent_duplicate_tus};
    const cg::test::Registrar reg_dry{
        "incr.fp.dry_run",
        &fp_dry_run_writes_nothing};
    const cg::test::Registrar reg_dryplan{
        "incr.fp.dry_run_plan",
        &fp_dry_run_plan_matches};
    const cg::test::Registrar reg_drift{
        "incr.equiv.case_drift",
        &equiv_case_drift};
    const cg::test::Registrar reg_retired{
        "incr.fp.retired_digest",
        &fp_retired_digest_pruned};
    const cg::test::Registrar reg_failedhash{
        "incr.fp.failed_tu_hash",
        &fp_failed_tu_content_hash};
    const cg::test::Registrar reg_drybytes{
        "incr.fp.dry_run_bytes",
        &fp_dry_run_dirty_bytes};
    // 文本回退算术恒等式：摘要的回退总数必须
    // 等于 parse-ok + still-failed（规划器的计划数与运行的
    // 实际数过去在一行里是两个不同的数——实测
    // "333 text fallbacks (155 parse ok, 450 still failed)"）。此处每个 TU
    // 都被迫走上回退路径，ok+failed 必须覆盖语料且
    // 总数必须精确等于其和。
    void fp_pch_fallback_identity(R& r)
    {
        cg::test::ScratchDir scratch{fs::path{"ccg-incr-scratch"} / "pch-idem"};
        const fs::path&      base = scratch.base;
        const fs::path       tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path    db_file = base / "ccg.db";
        const std::string cdb = (tree / "compile_commands.json").string();
        std::vector<cg::clang::CompileCommand> commands =
            cg::clang::load(cdb, {});
        cg::test::check(r, !commands.empty(), "fixture db loads");
        for (cg::clang::CompileCommand& c : commands)
        {
            c.pch.status = cg::clang::PchUse::Status::text_fallback;
            c.pch.note = "unit-test forced fallback";
            c.pch.identity = "idem";
            c.pch_fallback_argv = c.argv;
        }
        db::GraphStore          store{db_file.string()};
        cg::graph::IndexOptions opt;
        opt.roots = {cg::util::norm_path(tree.generic_string())};
        opt.compile_db_path = cdb;
        opt.db_path = db_file.string();
        cg::graph::Indexer            indexer{store, std::move(opt)};
        const cg::graph::IndexSummary sum = indexer.run(commands);
        cg::test::check(
            r,
            sum.pch_fallbacks == sum.pch_fallback_ok + sum.pch_fallback_failed
                && sum.pch_fallback_ok + sum.pch_fallback_failed
                       == static_cast<std::int64_t>(commands.size())
                && sum.failed == 0,
            std::format(
                "fallback total == parse-ok + still-failed == corpus "
                "(total {}, ok {}, failed {}, corpus {}, failed TUs {})",
                sum.pch_fallbacks,
                sum.pch_fallback_ok,
                sum.pch_fallback_failed,
                commands.size(),
                sum.failed));
    }

    const cg::test::Registrar reg_pchidem{
        "incr.fp.pch_fallback_identity",
        &fp_pch_fallback_identity};
    const cg::test::Registrar reg_missing{
        "incr.fp.missing_entry_status",
        &fp_missing_entry_status};
    // 分歧重复条目的解析多重性变化（实测复现）：(file, digest) 指纹设计让每条
    // 编译数据库条目一行新鲜度，所以 main 合法地
    // 出现在两条不同命令下。删掉其一会让被删
    // 解析的出现贡献留在原地——每个幸存摘要
    // 都命中、运行报全跳过，共享头点位
    // 一直多一个幻影加成（occ 7 对全新全量的 6）直到 --full；
    // 增加第二条分歧条目则以同样方式漏掉新解析的
    // 加成。main 活条目数变化必须重覆盖 main 的
    // 闭包，让出现计数器只从活条目重建。
    void equiv_dup_entry_multiplicity(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "dup-multiplicity"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "dup-multiplicity baseline indexes full and clean");

        // 给 sim/engine.cpp 增加一条分歧的第二条目（多一个旗标）。
        const fs::path    cdb = tree / "compile_commands.json";
        const std::string original = read_file(cdb);
        const std::size_t hit = original.find("sim/engine.cpp");
        const std::size_t entry_begin = hit == std::string::npos
                                            ? std::string::npos
                                            : original.rfind('{', hit);
        const std::size_t entry_end = hit == std::string::npos
                                          ? std::string::npos
                                          : original.find('}', hit);
        cg::test::check(
            r,
            entry_begin != std::string::npos && entry_end != std::string::npos,
            "dup-multiplicity engine entry located");
        if (entry_begin == std::string::npos || entry_end == std::string::npos)
        {
            return;
        }
        std::string flagged =
            original.substr(entry_begin, entry_end - entry_begin + 1);
        const std::size_t flag_at = flagged.find("-std=c++23");
        if (flag_at != std::string::npos)
        {
            flagged.replace(
                flag_at,
                std::string_view{"-std=c++23"}.size(),
                "-std=c++23 -DINCR_DUP_PROBE");
        }
        write_file(cdb, add_db_entry(original, flagged));

        const cg::graph::IndexSummary added = index_tree(tree, db_inc);
        cg::test::check(
            r,
            added.tus == 7 && added.failed == 0,
            std::format(
                "dup-multiplicity add indexes 7 TUs (tus "
                "{}, failed {})",
                added.tus,
                added.failed));
        compare_full_reference(
            r,
            base,
            tree,
            db_inc,
            "dup-multiplicity-add",
            "add");

        // 再删掉它：回到原始单条目。修复前运行
        // 在此处全跳过并留着被删解析的加成。
        write_file(cdb, original);
        const cg::graph::IndexSummary dropped = index_tree(tree, db_inc);
        cg::test::check(
            r,
            dropped.mode == "incremental" && dropped.failed == 0
                && dropped.stale >= 1,
            std::format(
                "dup-multiplicity drop re-parses the "
                "closure (stale {}, skipped {})",
                dropped.stale,
                dropped.skipped));
        compare_full_reference(
            r,
            base,
            tree,
            db_inc,
            "dup-multiplicity-drop",
            "drop");

        // 收敛：多重性变化不得让后续运行翻来覆去。
        const cg::graph::IndexSummary settled = index_tree(tree, db_inc);
        cg::test::check(
            r,
            settled.skipped == 6 && settled.stale == 0,
            std::format(
                "dup-multiplicity settles to skipped-all "
                "(skipped {}, stale {})",
                settled.skipped,
                settled.stale));
    }

    const cg::test::Registrar reg_deadclass{
        "incr.equiv.dead_same_name_class_removed",
        &equiv_dead_same_name_class_removed};
    const cg::test::Registrar reg_deadclasshdr{
        "incr.equiv.dead_same_name_class_removed_in_header",
        &equiv_dead_same_name_class_removed_in_header};
    const cg::test::Registrar reg_dupmult{
        "incr.equiv.dup_entry_multiplicity",
        &equiv_dup_entry_multiplicity};
    const cg::test::Registrar reg_drypurged{
        "incr.fp.dry_run_purged",
        &fp_dry_run_purged_matches};
    const cg::test::Registrar reg_missinghash{
        "incr.fp.missing_main_hash",
        &fp_missing_main_content_hash};
    const cg::test::Registrar reg_includecase{
        "incr.equiv.include_case",
        &equiv_include_case_consistency};
    const cg::test::Registrar reg_updseed{
        "incr.equiv.update_seed",
        &equiv_update_seed};
    const cg::test::Registrar reg_voteinst{
        "incr.equiv.use_site_instance_zero_vote",
        &equiv_use_site_instance_zero_vote};
    const cg::test::Registrar reg_votedup{
        "incr.equiv.dup_entry_one_vote_per_entry",
        &equiv_dup_entry_one_vote_per_entry};
    const cg::test::Registrar reg_voteshallow{
        "incr.behavior.shallow_reference_keeps_row",
        &behavior_shallow_reference_keeps_row};
    const cg::test::Registrar reg_voteshallowhdr{
        "incr.behavior.shallow_reference_header_site",
        &behavior_shallow_reference_header_site};
    const cg::test::Registrar reg_votefailed{
        "incr.behavior.failed_entry_macro_keeps_children",
        &behavior_failed_entry_macro_keeps_children};
    const cg::test::Registrar reg_votecrash{
        "incr.behavior.contribution_crash_consistency",
        &behavior_contribution_crash_consistency};
    const cg::test::Registrar reg_sweepresurrect{
        "incr.behavior.swept_file_row_resurrects_on_reuse",
        &behavior_swept_file_row_resurrects_on_reuse};
    const cg::test::Registrar reg_reconpartial{
        "incr.equiv.partial_reread_no_false_death",
        &equiv_partial_reread_no_false_death};
    const cg::test::Registrar reg_recontruedeath{
        "incr.equiv.emitter_leaving_true_death",
        &equiv_emitter_leaving_true_death};
    const cg::test::Registrar reg_leavingbasepass2{
        "incr.equiv.leaving_tu_base_emitted_in_pass2",
        &equiv_leaving_tu_base_emitted_in_pass2};
    const cg::test::Registrar reg_multientrylivebase{
        "incr.equiv.multi_entry_dead_derived_live_base",
        &equiv_multi_entry_dead_derived_live_base};
    const cg::test::Registrar reg_specanchor{
        "incr.equiv.specializes_anchor_instance_rows",
        &equiv_specializes_anchor_instance_rows};
    const cg::test::Registrar reg_parentanchor{
        "incr.equiv.parent_anchor_cross_file_children",
        &equiv_parent_anchor_cross_file_children};
    const cg::test::Registrar reg_lambdadrift{
        "incr.equiv.lambda_line_key_drift",
        &equiv_lambda_line_key_drift};

    // ------------------------------------------ 类型别名边目标
    //
    // 类型别名边的目标按声明取身份：改掉目标的定义体、把目标挪到另一个
    // 命名空间、把目标连同声明它的头文件一起删掉后增量索引，别名边随之
    // 变化，并与全量重建逐行相同。
    //
    // 语料（write_alias_target_corpus）：target.hpp 在 `thing_ns` 命名空间里
    // 定义记录 Thing；alias.hpp 包含它并起两个别名（Handle = Thing、Ptr =
    // Thing*）；两个主文件都包含 alias.hpp。别名边只在 alias.hpp 里发射，
    // 每条被两个主文件各观察到一次、折叠成一行。删掉 target.hpp 后两个主
    // 文件都解析失败，这一步的全量参照天然带着这两个失败，走允许合法失
    // 败形态的比较（compare_full_reference_dirty）。

    /**
     * @brief 写出类型别名目标语料：Thing 定义在 thing_ns 里，成员表为 body。
     */
    void write_alias_target_corpus(
        const fs::path&  tree,
        std::string_view thing_ns,
        std::string_view body)
    {
        const std::string ns{thing_ns};
        write_file(
            tree / "target.hpp",
            "#pragma once\nnamespace " + ns + " {\nstruct Thing { "
                + std::string{body} + " };\n}\n");
        write_file(
            tree / "alias.hpp",
            "#pragma once\n#include \"target.hpp\"\nusing Handle = " + ns
                + "::Thing;\nusing Ptr = " + ns + "::Thing*;\n");
        write_file(
            tree / "use_a.cpp",
            "#include \"alias.hpp\"\nint use_a() { Handle h{}; return h.v; }\n");
        write_file(
            tree / "use_b.cpp",
            "#include \"alias.hpp\"\nint use_b() { Ptr p = nullptr; return p ? 1 : 0; }\n");
        write_file(
            tree / "compile_commands.json",
            "[\n"
            "  {\"directory\": \".\", \"file\": \"use_a.cpp\", "
            "\"command\": \"c++ -std=c++23 -I . -c use_a.cpp -o use_a.o\"},\n"
            "  {\"directory\": \".\", \"file\": \"use_b.cpp\", "
            "\"command\": \"c++ -std=c++23 -I . -c use_b.cpp -o use_b.o\"}\n"
            "]");
    }

    /**
     * @brief 起点别名（唯一键以 src_key_prefix 开头）的类型别名边的目标
     *        唯一键；没有这种边时为空串。
     */
    [[nodiscard]]
    auto type_alias_edge_target_key(
        db::GraphStore&  store,
        std::string_view src_key_prefix) -> std::string
    {
        for (const db::EdgeRow& e :
             db::edges_of_type(store, db::EdgeType::TypeAlias))
        {
            const auto src = db::get_symbol(store, e.src);
            const auto dst = db::get_symbol(store, e.dst);
            if (src && dst && src->unique_key.starts_with(src_key_prefix))
            {
                return dst->unique_key;
            }
        }
        return {};
    }

    /**
     * @brief 增量库的类型别名边终点断言：两个别名都连到 `thing_ns` 命名空间
     *        里 target.hpp 中的 Thing，把握 1.0。
     */
    void check_alias_edges_to(
        R&               r,
        const fs::path&  db_file,
        std::string_view thing_ns,
        std::string_view label)
    {
        db::GraphStore store{db_file.string()};
        for (const std::string_view alias :
             {"type_alias||Handle|", "type_alias||Ptr|"})
        {
            const std::string target = type_alias_edge_target_key(store, alias);
            cg::test::check(
                r,
                target.starts_with(
                    std::string{"record|"} + std::string{thing_ns} + "|Thing|")
                    && target.ends_with("target.hpp"),
                std::format(
                    "[{}] {} -> Thing in namespace {} via target.hpp (got '{}')",
                    label,
                    alias,
                    thing_ns,
                    target));
        }
    }

    void equiv_alias_target_rebound(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "alias-target"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_alias_target_corpus(tree, "old", "int v;");
        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0 && first.unresolved == 0,
            std::format(
                "[alias-target] baseline indexes full and clean (failed={}, "
                "unresolved={})",
                first.failed,
                first.unresolved));
        check_alias_edges_to(r, db_inc, "old", "alias-target");

        // 改掉目标的定义体：键只认类别、作用域、名字与文件，两条别名边原样
        // 保留（与全量重建相同）。
        write_alias_target_corpus(tree, "old", "int v; long extra;");
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0
                && second.stale == 2,
            std::format(
                "[alias-target] definition edit re-parses both mains "
                "(mode={}, stale={})",
                second.mode,
                second.stale));
        check_alias_edges_to(r, db_inc, "old", "alias-target-body");
        compare_full_reference(
            r,
            base,
            tree,
            db_inc,
            "alias-target-body",
            "full-body");

        // 把目标挪到另一个命名空间（别名写法跟着改）：两条别名边的终点换成
        // 新命名空间里的记录，旧命名空间里的记录随之消失。
        write_alias_target_corpus(tree, "moved", "int v; long extra;");
        const cg::graph::IndexSummary third = index_tree(tree, db_inc);
        cg::test::check(
            r,
            third.mode == "incremental" && third.failed == 0
                && third.stale == 2,
            std::format(
                "[alias-target] namespace move re-parses both mains "
                "(mode={}, stale={})",
                third.mode,
                third.stale));
        check_alias_edges_to(r, db_inc, "moved", "alias-target-moved");
        cg::test::check(
            r,
            !vote_corpus_has_symbol(db_inc, tree, "record|old|Thing|"),
            "[alias-target-moved] the record in the old namespace is gone");
        compare_full_reference(
            r,
            base,
            tree,
            db_inc,
            "alias-target-moved",
            "full-moved");

        // 把目标整个删掉（连声明它的 target.hpp 一起删）：两个主文件都因为
        // 找不到这个头文件而解析失败，库里的符号与边清空。
        std::error_code ec;
        (void)fs::remove(tree / "target.hpp", ec);
        const cg::graph::IndexSummary fourth = index_tree(tree, db_inc);
        cg::test::check(
            r,
            fourth.mode == "incremental" && fourth.stale == 2
                && fourth.failed == 2,
            std::format(
                "[alias-target-gone] removing the target outright fails "
                "both mains (mode={}, stale={}, failed={})",
                fourth.mode,
                fourth.stale,
                fourth.failed));
        cg::test::check(
            r,
            stripped_symbol_keys(db_inc, tree).empty(),
            "[alias-target-gone] no symbol survives");
        compare_full_reference_dirty(
            r,
            base,
            tree,
            db_inc,
            "alias-target-gone");
    }

    const cg::test::Registrar reg_alias_target{
        "incr.equiv.alias_target_rebound",
        &equiv_alias_target_rebound};

    // ------------------------------------------------ 分析暖启动 ----------
    //
    // 增量类型传播/派发路径（analysis_slots 暖启动 + 脏
    // 闭包重算）必须守住比上方图投影更强的不变量：
    // 穿过一串编辑，派生数据——每个
    // call_sites 解析列与持久化的槽位终态——
    // 始终等于同一最终树的从零全量重索引。
    // static_type_id 刻意不进投影：数值 id 是库内局部量，两个库
    // 各自编 id 不可直接比对（其余列都按 unique_key/文本映射）。
    // 其取值面（receiver_static 首键）自静态判证列分列后逐轮稳定，
    // 轮间漂移由 incr.equiv.receiver_static_idempotent_reparse 钉住。
    struct AnalysisProjection
    {
        std::multiset<std::string>         sites;
        std::map<std::string, std::string> slots;
    };

    [[nodiscard]]
    auto analysis_projection(const fs::path& db_file, const std::string& strip)
        -> AnalysisProjection
    {
        db::GraphStore                    store{db_file.string()};
        AnalysisProjection                out;
        std::map<db::FileId, std::string> path_of;
        for (const db::FileRow& fr : db::all_files(store))
        {
            path_of.emplace(fr.id, fr.path);
        }
        std::map<db::SymId, std::string> key_of;
        for (const db::FullSymbolRow& s : db::all_symbol_rows(store))
        {
            key_of.emplace(s.id, s.unique_key);
        }
        for (const db::CallSiteRow& cs : db::all_call_sites(store))
        {
            out.sites.insert(strip_tree(
                std::format(
                    "{} | {} | {}:{} | callee={} virt={} ind={} ext={} -> "
                    "name={} ns={} parent={} sig={} const={} id={} "
                    "method={} recv={} static={} resolved={} conf={} "
                    "cand={} reason={}",
                    key_of.count(cs.caller_id) ? key_of.at(cs.caller_id)
                                               : std::string{"?"},
                    cs.file_id != 0 && path_of.count(cs.file_id)
                        ? path_of.at(cs.file_id)
                        : std::string{"?"},
                    cs.line,
                    cs.col,
                    cs.callee_key,
                    cs.is_virtual,
                    cs.indirect,
                    cs.callee_external,
                    cs.callee_name,
                    cs.callee_ns,
                    cs.callee_parent,
                    cs.callee_sig.has_value()
                        ? std::format("{}", *cs.callee_sig)
                        : std::string{"~"},
                    cs.callee_const,
                    // 被调方编号是库内局部量，一律换成唯一键再比。
                    cs.callee_id.has_value() && key_of.contains(*cs.callee_id)
                        ? key_of.at(*cs.callee_id)
                        : std::string{"~"},
                    cs.method_key,
                    cs.receiver_types,
                    cs.receiver_static,
                    cs.resolved,
                    cs.confidence,
                    cs.candidates,
                    cs.fallback_reason),
                strip));
        }
        for (const db::AnalysisSlotRow& row : store.all_analysis_slots())
        {
            // 槽行里只有稳定编号；两个库各自的编号体系不同，投影一律经
            // 各自的字符串表反查成文本再比。
            std::string key = strip_tree(store.str_of(row.id.owner), strip);
            key.push_back('\x1f');
            key += store.str_of(row.id.var);
            out.slots.emplace(
                key,
                std::format(
                    "{} | conf={} src={} reason={} "
                    "trunc={}",
                    strip_tree(store.type_set_text(row.type_ids), strip),
                    row.confidence,
                    row.source,
                    strip_tree(row.reason, strip),
                    row.truncated));
        }
        return out;
    }

    void expect_analysis_equal(
        R&                 r,
        const fs::path&    inc,
        const fs::path&    full,
        std::string_view   label,
        const std::string& strip_inc,
        const std::string& strip_full)
    {
        const AnalysisProjection a = analysis_projection(inc, strip_inc);
        const AnalysisProjection b = analysis_projection(full, strip_full);
        if (const auto d = first_map_diff(a.slots, b.slots); !d.first.empty())
        {
            cg::test::check(
                r,
                false,
                std::format(
                    "[{}] analysis_slots differ at '{}': inc {} vs "
                    "full {}",
                    label,
                    d.first,
                    d.first.empty() ? std::string{} : a.slots.at(d.first),
                    d.second));
            return;
        }
        if (const std::string d = multiset_diff(a.sites, b.sites); !d.empty())
        {
            cg::test::check(
                r,
                false,
                std::format(
                    "[{}] call_sites resolution differs: "
                    "'{}'",
                    label,
                    d));
            return;
        }
        cg::test::check(
            r,
            true,
            std::format(
                "[{}] analysis projection incremental == full reindex",
                label));
    }

    /// 全量参照尾（库面与分析面双比对）：比对后清理参照树与库。
    void compare_full_analysis_reference(
        R&               r,
        const fs::path&  base,
        const fs::path&  tree,
        const fs::path&  db_inc,
        std::string_view label)
    {
        std::error_code ec;
        const fs::path  tree2 = base / "tree-ref";
        (void)fs::remove_all(tree2, ec);
        copy_tree(tree, tree2);
        const fs::path db_full = base / "ref.db";
        (void)fs::remove(db_full, ec);
        (void)index_tree(tree2, db_full);
        expect_equal(
            r,
            db_inc,
            db_full,
            label,
            cg::util::norm_path(tree.generic_string()),
            cg::util::norm_path(tree2.generic_string()));
        expect_analysis_equal(
            r,
            db_inc,
            db_full,
            label,
            cg::util::norm_path(tree.generic_string()),
            cg::util::norm_path(tree2.generic_string()));
        (void)fs::remove_all(tree2, ec);
        (void)fs::remove(db_full, ec);
    }

    /// 分析批以增量路径收敛的元数据断言。
    void expect_incremental_analysis_meta(
        R&               r,
        const fs::path&  db_inc,
        std::string_view label)
    {
        db::GraphStore store{db_inc.string()};
        cg::test::check(
            r,
            store.meta("analysis_incremental").value_or("?") == "1"
                && store.meta("analysis_closure").has_value(),
            std::format(
                "[{}] commit converged via the incremental path "
                "(meta {})",
                label,
                store.meta("analysis_incremental").value_or("?")));
    }

    void equiv_analysis_warmstart(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "analysis-warm"};
        const fs::path& base = scratch.base;
        std::error_code ec;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path db_inc = base / "inc.db";

        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "analysis-warm baseline indexes full and clean");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                store.meta("analysis_incremental").value_or("?") == "0",
                "baseline commit runs the full path (no warm state yet)");
            cg::test::check(
                r,
                !store.all_analysis_slots().empty(),
                "baseline persists the L2 slot terminal state");
        }

        // 编辑 1：删掉 FastMomentumStrategy::on_tick 的
        // kick 块——脏文件里喂给 MarketOrder 构造函数
        // 与 OrderBook::add 的点位消失，干净文件的形参槽
        // 失去旧实参流（捕获旧被调方下游播种）。
        {
            const fs::path victim = tree / "strategy" / "momentum.cpp";
            std::string    text = read_file(victim);
            constexpr std::string_view kick =
                "        if (px > trigger_)\n        {\n            "
                "market::MarketOrder kick(2, 50, core::Side::buy, px);\n"
                "            const_cast<market::exec::OrderBook&>(book())"
                ".add(kick);\n            infra::log_info(\"fast kick\");\n"
                "        }";
            const std::size_t at = text.find(kick);
            cg::test::check(
                r,
                at != std::string::npos,
                "analysis-warm kick block anchor found");
            if (at != std::string::npos)
            {
                write_file(
                    victim,
                    text.replace(at, kick.size(), "        (void)trigger_;"));
            }
        }
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0,
            "analysis-warm edit run is incremental and clean");
        expect_incremental_analysis_meta(r, db_inc, "kick-delete");
        compare_full_analysis_reference(r, base, tree, db_inc, "kick-delete");

        // 编辑 2：main.cpp 体编辑（脏闭包根在持有者槽）。
        append_file(
            tree / "main.cpp",
            "\nnamespace incr_warm {\nint warm_marker()\n{\n    return "
            "1;\n}\n}  // namespace incr_warm\n");
        const cg::graph::IndexSummary third = index_tree(tree, db_inc);
        cg::test::check(
            r,
            third.mode == "incremental" && third.failed == 0,
            "analysis-warm main edit run is incremental and clean");
        expect_incremental_analysis_meta(r, db_inc, "main-edit");
        compare_full_analysis_reference(r, base, tree, db_inc, "main-edit");

        // 编辑 3：移除死 StaleStrategy 类——extends/overrides
        // 边集变化（层级摘要翻转 -> 派发升级）加
        // 喂给跨文件扇入检测的注定符号捕获。
        {
            const fs::path    hpp = tree / "strategy" / "momentum.hpp";
            std::string       text = read_file(hpp);
            const std::size_t at = text.find(stale_class_decl);
            cg::test::check(
                r,
                at != std::string::npos,
                "analysis-warm dead class declaration found");
            if (at != std::string::npos)
            {
                write_file(hpp, text.erase(at, stale_class_decl.size()));
            }
            const fs::path    cpp = tree / "strategy" / "momentum.cpp";
            std::string       body = read_file(cpp);
            const std::size_t at2 = body.find(stale_class_defs);
            cg::test::check(
                r,
                at2 != std::string::npos,
                "analysis-warm dead class definitions found");
            if (at2 != std::string::npos)
            {
                write_file(cpp, body.erase(at2, stale_class_defs.size()));
            }
        }
        const cg::graph::IndexSummary fourth = index_tree(tree, db_inc);
        cg::test::check(
            r,
            fourth.failed == 0,
            "analysis-warm hierarchy edit run is clean");
        expect_incremental_analysis_meta(r, db_inc, "class-delete");
        compare_full_analysis_reference(r, base, tree, db_inc, "class-delete");

        // 收敛：零增量重跑保持投影相等（空脏集
        // 暖启动一切——近乎零工作量、无漂移）。
        const cg::graph::IndexSummary fifth = index_tree(tree, db_inc);
        cg::test::check(
            r,
            fifth.skipped == first.tus && fifth.stale == 0 && fifth.failed == 0,
            std::format(
                "analysis-warm settles to skipped-all "
                "(skipped {}, stale {})",
                fifth.skipped,
                fifth.stale));
        expect_incremental_analysis_meta(r, db_inc, "no-delta");
        compare_full_analysis_reference(r, base, tree, db_inc, "no-delta");
    }

    const cg::test::Registrar reg_warm{
        "incr.equiv.analysis_warmstart",
        &equiv_analysis_warmstart};

    // ------------------------------------------------ 快照有效性门 ----------
    //
    // 快照只是加速器，有效性由库里的整体哈希判定：启动时读库里的哈希与
    // 字节数，把文件算一遍，对上才用。下面在真实的索引路径上（文件库、
    // 提交段里序列化并记键、提交后落盘、下一轮启动时核对）逐个构造被
    // 拒的状态，断言状态键报出对应原因、分析结果与命中的一轮逐项相同、
    // 被拒之后的那一轮照常写出能与库里的键配对的新快照。

    /** @brief 另开连接读一个元数据键（缺键为空）。 */
    [[nodiscard]]
    auto meta_value(const fs::path& db_file, std::string_view key)
        -> std::optional<std::string>
    {
        db::GraphStore store{db_file.string()};
        return store.meta(key);
    }

    /** @brief 另开连接写一个元数据键。 */
    void put_meta_value(
        const fs::path&  db_file,
        std::string_view key,
        std::string_view value)
    {
        db::GraphStore store{db_file.string()};
        store.set_meta(key, value);
    }

    /** @brief 另开连接删一个元数据键。 */
    void drop_meta_value(const fs::path& db_file, std::string_view key)
    {
        db::GraphStore store{db_file.string()};
        store.erase_meta(key);
    }

    /** @brief 库对应的快照文件路径（与提交段的约定一致）。 */
    [[nodiscard]]
    auto snapshot_of(const fs::path& db_file) -> fs::path
    {
        return cg::analysis::snap::snapshot_path(db_file.string());
    }

    /** @brief 当前程序的身份串（文件头里的那一份与哈希种子都取自它）。 */
    [[nodiscard]]
    auto program_identity() -> std::string
    {
        return cg::analysis::snap::program_identity(
            static_cast<std::uint32_t>(cg::analysis::analysis_slots_ver));
    }

    /** @brief 文件字节在给定身份串下的整体哈希（与库里的记法一致）。 */
    [[nodiscard]]
    auto snapshot_file_hash(std::string_view bytes, std::string_view identity)
        -> std::uint64_t
    {
        return cg::analysis::snap::file_hash(
            std::as_bytes(std::span{bytes}),
            identity);
    }

    /** @brief 文件在给定偏移处的一个字节按位取反。 */
    void flip_byte(const fs::path& file, std::size_t at)
    {
        std::string text = read_file(file);
        text[at] =
            static_cast<char>(static_cast<unsigned char>(text[at]) ^ 0x55U);
        write_file(file, text);
    }

    /** @brief 把文件从给定偏移起的一段字节换成新内容（等长）。 */
    void patch_bytes(
        const fs::path&  file,
        std::size_t      at,
        std::string_view patch)
    {
        std::string text = read_file(file);
        std::copy(
            patch.begin(),
            patch.end(),
            text.begin() + static_cast<std::ptrdiff_t>(at));
        write_file(file, text);
    }

    /** @brief 截掉文件末尾的若干字节。 */
    void cut_tail(const fs::path& file, std::size_t count)
    {
        std::string text = read_file(file);
        text.resize(text.size() - count);
        write_file(file, text);
    }

    /**
     * @brief 快照某一段的数据起点，按文件布局硬读：头部 80 字节、身份
     *        串 96 字节，段目录从 176 起、每条 24 字节，偏移字段在条目
     *        开头 8 字节之后。
     */
    [[nodiscard]]
    auto snapshot_segment_offset(const std::string& bytes, std::size_t segment)
        -> std::size_t
    {
        constexpr std::size_t directory_at = 176;
        constexpr std::size_t entry_bytes = 24;
        constexpr std::size_t offset_field = 8;
        std::uint64_t         offset = 0;
        std::memcpy(
            &offset,
            bytes.data() + directory_at + segment * entry_bytes + offset_field,
            sizeof(offset));
        return static_cast<std::size_t>(offset);
    }

    /**
     * @brief 一轮索引之后跨轮比对的分析面：槽终态、调用点派发列与规模
     *        计数。
     */
    struct AnalysisFacts
    {
        AnalysisProjection analysis;
        std::int64_t       type_hints = 0;
        std::int64_t       edges = 0;
        std::int64_t       call_sites = 0;
    };

    /** @brief 读出库里当前的分析面（路径按树根归一）。 */
    [[nodiscard]]
    auto analysis_facts(const fs::path& db_file, const std::string& strip)
        -> AnalysisFacts
    {
        AnalysisFacts out;
        out.analysis = analysis_projection(db_file, strip);
        db::GraphStore  store{db_file.string()};
        const db::Stats st = db::stats(store);
        out.type_hints = st.type_hints;
        out.edges = st.edges;
        out.call_sites = st.call_sites;
        return out;
    }

    /** @brief 两份分析面是否逐项相同。 */
    [[nodiscard]]
    auto same_facts(const AnalysisFacts& a, const AnalysisFacts& b) -> bool
    {
        return a.type_hints == b.type_hints && a.edges == b.edges
               && a.call_sites == b.call_sites
               && a.analysis.slots == b.analysis.slots
               && a.analysis.sites == b.analysis.sites;
    }

    /**
     * @brief 跑一轮无改动的索引，核对快照状态键、落盘结果、分析面，以
     *        及库里的键与盘上的文件是否成对。
     */
    void expect_snapshot_run(
        R&                   r,
        const fs::path&      tree,
        const fs::path&      db_file,
        std::string_view     label,
        std::string_view     want_state,
        const AnalysisFacts& want)
    {
        const cg::graph::IndexSummary sum = index_tree(tree, db_file);
        cg::test::check(
            r,
            sum.failed == 0 && sum.stale == 0,
            std::format("[{}] the run is clean", label));
        const std::string got_state =
            meta_value(db_file, "analysis_snap_state").value_or("?");
        cg::test::check(
            r,
            got_state == want_state,
            std::format(
                "[{}] snapshot state is {} (got {})",
                label,
                want_state,
                got_state));
        cg::test::check(
            r,
            meta_value(db_file, "analysis_snap_write_state").value_or("")
                == "ok",
            std::format(
                "[{}] the snapshot is persisted after the commit",
                label));
        const std::string strip = cg::util::norm_path(tree.generic_string());
        cg::test::check(
            r,
            same_facts(analysis_facts(db_file, strip), want),
            std::format("[{}] the analysis result is unchanged", label));
        const auto        hash = meta_value(db_file, "analysis_snapshot_hash");
        const auto        bytes = meta_value(db_file, "analysis_snap_bytes");
        const std::string on_disk = read_file(snapshot_of(db_file));
        const bool        paired =
            hash.has_value() && bytes.has_value()
            && std::stoull(*bytes) == on_disk.size()
            && std::stoull(*hash)
                   == snapshot_file_hash(on_disk, program_identity());
        cg::test::check(
            r,
            paired,
            std::format(
                "[{}] the stored keys describe the file on disk",
                label));
    }

    /**
     * @brief 快照有效性门在真实索引路径上的行为：命中、被篡改、被截
     *        断、旧格式、另一个程序版本写的、文件不在、库里没有键、
     *        库里的哈希键被改或不是数字。
     *
     * @internal 每个场景之后库与文件都回到成对状态（被拒的一轮按冷启动
     *           重算并写出新快照），下一个场景在这个基础上再破坏。
     */
    void snapshot_verdict_gate(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "snapshot-gate"};
        const fs::path& base = scratch.base;
        std::error_code ec;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path    db_inc = base / "inc.db";
        const fs::path    snap_file = snapshot_of(db_inc);
        const std::string strip = cg::util::norm_path(tree.generic_string());

        // 首轮全量：启动时库里没有哈希键，不开文件；提交后库里记上哈
        // 希与字节数，文件在提交之后落盘。
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "snapshot-gate baseline indexes full and clean");
        const AnalysisFacts facts = analysis_facts(db_inc, strip);
        {
            const std::string on_disk = read_file(snap_file);
            const auto hash = meta_value(db_inc, "analysis_snapshot_hash");
            const auto bytes = meta_value(db_inc, "analysis_snap_bytes");
            const bool described =
                hash.has_value() && bytes.has_value()
                && std::stoull(*bytes) == on_disk.size()
                && std::stoull(*hash)
                       == snapshot_file_hash(on_disk, program_identity());
            cg::test::check(
                r,
                !on_disk.empty() && !facts.analysis.slots.empty() && described,
                "the baseline keys describe the snapshot on disk");
            cg::test::check(
                r,
                meta_value(db_inc, "analysis_snap_state").value_or("?")
                    == "miss:off",
                "the baseline starts without a hash key");
        }
        expect_snapshot_run(r, tree, db_inc, "hit", "hit", facts);

        // 槽记录段里改一个字节：浅查全过，整体哈希对不上。
        {
            const std::string bytes = read_file(snap_file);
            flip_byte(snap_file, snapshot_segment_offset(bytes, 1) + 16);
        }
        expect_snapshot_run(
            r,
            tree,
            db_inc,
            "tampered byte",
            "miss:hash",
            facts);

        // 截掉末尾 8 个字节：字节数与库里的不等。
        cut_tail(snap_file, 8);
        expect_snapshot_run(r, tree, db_inc, "truncated", "miss:size", facts);

        // 旧格式的文件（魔数 CCGSNAP1 与 CCGSNAP3），字节数相同：均按版本不
        // 符拒。
        patch_bytes(snap_file, 0, "CCGSNAP1");
        expect_snapshot_run(
            r,
            tree,
            db_inc,
            "old format",
            "miss:fmt-ver",
            facts);
        patch_bytes(snap_file, 0, "CCGSNAP3");
        expect_snapshot_run(
            r,
            tree,
            db_inc,
            "old format v3",
            "miss:fmt-ver",
            facts);

        // 另一个版本的程序写出来的一对：文件头里的身份串不同，库里的哈
        // 希键也是按那个身份串算出来的（自洽的一对）。当前程序只按自
        // 己的身份串核对，身份串这一步就否决。
        {
            constexpr std::size_t identity_at = 80;
            patch_bytes(snap_file, identity_at, "9");
            const std::string forged = "9" + program_identity().substr(1);
            put_meta_value(
                db_inc,
                "analysis_snapshot_hash",
                std::to_string(
                    snapshot_file_hash(read_file(snap_file), forged)));
        }
        expect_snapshot_run(
            r,
            tree,
            db_inc,
            "foreign pair",
            "miss:identity",
            facts);

        // 文件被删：打开失败，走冷启动。
        (void)fs::remove(snap_file, ec);
        expect_snapshot_run(
            r,
            tree,
            db_inc,
            "missing file",
            "miss:open",
            facts);

        // 库里没有哈希键（上一轮序列化失败的库，或更早的程序写的
        // 库）：不装配恢复请求，文件都不开。
        drop_meta_value(db_inc, "analysis_snapshot_hash");
        drop_meta_value(db_inc, "analysis_snap_bytes");
        expect_snapshot_run(r, tree, db_inc, "no keys", "miss:off", facts);

        // 库里的哈希键被改：文件是好的也对不上。
        {
            const std::uint64_t current =
                std::stoull(*meta_value(db_inc, "analysis_snapshot_hash"));
            put_meta_value(
                db_inc,
                "analysis_snapshot_hash",
                std::to_string(current + 1));
        }
        expect_snapshot_run(
            r,
            tree,
            db_inc,
            "altered hash key",
            "miss:hash",
            facts);

        // 库里的哈希键不是数字：按零处理，对不上，提交段不抛异常。
        put_meta_value(db_inc, "analysis_snapshot_hash", "abc");
        expect_snapshot_run(
            r,
            tree,
            db_inc,
            "non-numeric hash key",
            "miss:hash",
            facts);

        // 被拒的每一轮都重写了快照：最后一轮命中。
        expect_snapshot_run(r, tree, db_inc, "healed", "hit", facts);
    }

    const cg::test::Registrar reg_snapshot_gate{
        "incr.snapshot.verdict_gate",
        &snapshot_verdict_gate};

    /**
     * @brief 触碰单个文件的修改时间（内容不变）再跑增量：快照命中、报的脏
     *        文件为零、重建的槽为零、分析面不变。
     */
    void snapshot_touch_mtime_no_dirty(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "snapshot-touch"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path    db_inc = base / "inc.db";
        const std::string strip = cg::util::norm_path(tree.generic_string());

        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "snapshot-touch baseline indexes full and clean");
        const AnalysisFacts facts = analysis_facts(db_inc, strip);
        cg::test::check(
            r,
            !facts.analysis.slots.empty(),
            "snapshot-touch baseline produces analysis slots");

        std::error_code ec;
        const auto      later =
            fs::file_time_type::clock::now() + std::chrono::hours{1};
        fs::last_write_time(tree / "main.cpp", later, ec);
        cg::test::check(r, !ec, "touched main.cpp modification time");

        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0
                && second.stale == 0 && second.fresh == 0,
            std::format(
                "mtime-only touch skips reparsing (mode {}, failed {}, stale "
                "{}, fresh {})",
                second.mode,
                second.failed,
                second.stale,
                second.fresh));
        const std::string snap_state =
            meta_value(db_inc, "analysis_snap_state").value_or("?");
        const std::string snap_dirty =
            meta_value(db_inc, "analysis_snap_dirty_files").value_or("?");
        const std::string snap_rebuilt =
            meta_value(db_inc, "analysis_snap_rebuilt_slots").value_or("?");
        cg::test::check(
            r,
            snap_state == "hit" && snap_dirty == "0" && snap_rebuilt == "0",
            std::format(
                "mtime-only touch keeps snapshot clean (state {}, dirty {}, "
                "rebuilt {})",
                snap_state,
                snap_dirty,
                snap_rebuilt));
        cg::test::check(
            r,
            same_facts(analysis_facts(db_inc, strip), facts),
            "mtime-only touch leaves the analysis result unchanged");
    }

    const cg::test::Registrar reg_snapshot_touch{
        "incr.snapshot.touch_mtime_no_dirty",
        &snapshot_touch_mtime_no_dirty};

    // ------------------------------------------------ 扇入延迟/收敛
    // ------------ 扇入等价回归（修复的固化）：生成共享头扇入语料
    // （fan TU 全含 shared.h， hold TU 带
    // -DFANIN_EXTRA 只含 cond.h——跳过批与宏差 TU 都在场），先 全量，再按 `ccg
    // update` 快速批的同一参数面（seed_files + defer_dispatch）
    // 重放共享头编辑，最后 converge_dispatch（--drain 的收敛尾部）。断言：
    // 延迟批正确标注 dispatch_stale 并撤走脏文件 vd 边；收敛批清掉标注、
    // 派发边回到基线值；整库行集（含 occurrences）与全量重索引逐行相等。
    // 该等价在实测大库 679 TU 上逐字节一致（dropped 33572 的增量与
    // dropped 529998 的全量提交后边表相同——"悬解丢弃"是逐发射观测口径，
    // 不是库终态损失）。
    void fanin_corpus(const fs::path& tree, int fan_count, int hold_count)
    {
        std::error_code ec;
        fs::create_directories(tree / "inc", ec);
        fs::create_directories(tree / "src", ec);
        write_file(
            tree / "inc" / "util.h",
            "#pragma once\nnamespace fanin {\ninline int util_step(int v) "
            "{ return v + 1; }\nstatic int util_local(int v) { return v * 3 "
            "+ 7; }\ninline int util_mix(int v) { return util_step(v) + "
            "util_local(v); }\nint fan_sink(int v);\n}  // namespace "
            "fanin\n");
        write_file(
            tree / "inc" / "cond.h",
            "#pragma once\n#include \"util.h\"\nnamespace fanin {\n#ifdef "
            "FANIN_EXTRA\ninline int rare_calc(int v) { return v * 5 + 1; "
            "}\n#endif\ntemplate <typename T>\nint rare_wrap(T v) { return "
            "rare_calc(v) + 2 + static_cast<int>(sizeof(T)); }\n}  // "
            "namespace fanin\n");
        write_file(
            tree / "inc" / "shared.h",
            "#pragma once\n#include \"cond.h\"\nnamespace fanin {\nstruct "
            "FanShape {\n    virtual int poke(int v) = 0;\n    virtual char "
            "tag() const = 0;\n    virtual ~FanShape();\n};\ninline int "
            "fan_twice(int v) { return fan_sink(v) + util_step(v); }\n}  // "
            "namespace fanin\n");
        std::string cdb = "[\n";
        for (int i = 0; i < fan_count; ++i)
        {
            const std::string name = std::format("fan_{:02}", i);
            std::string       body = std::format(
                "#include \"shared.h\"\nnamespace fanin {{\nstruct Fan{:02} : "
                "FanShape {{\n    int poke(int v) override {{ return v + {} + "
                "util_mix(v); }}\n    char tag() const override {{ return '{}'; "
                "}}\n}};\n",
                i,
                i,
                static_cast<char>('a' + i % 26));
            if (i == 0)
            {
                body += "int fan_sink(int v) { static int acc = 0; acc += v; "
                        "return acc + util_local(v); }\n";
            }
            body += std::format(
                "int fan_work_{:02}(FanShape& s, int v) {{\n    Fan{:02} d;\n    "
                "int r = s.poke(v) + d.poke(v) + d.tag();\n    return r + "
                "fan_twice(v);\n}}\n}}  // namespace fanin\n",
                i,
                i);
            write_file(tree / "src" / (name + ".cpp"), body);
            cdb += std::format(
                "  {{\n    \"directory\": \".\",\n    \"file\": "
                "\"src/{0}.cpp\",\n    \"command\": \"c++ -std=c++23 -I . -I "
                "inc -I X:/ccg-fake/toolchain/include/c++/v1 -I "
                "X:/ccg-fake/toolchain/include -c src/{0}.cpp -o {0}.o\"\n  }}",
                name);
            cdb += (i + 1 < fan_count + hold_count) ? ",\n" : "\n";
        }
        for (int i = 0; i < hold_count; ++i)
        {
            const std::string name = std::format("hold_{:02}", i);
            write_file(
                tree / "src" / (name + ".cpp"),
                std::format(
                    "#include \"cond.h\"\nnamespace fanin {{\nint "
                    "hold_work_{:02}(int v) {{\n    return "
                    "util_mix(v) + fan_sink(v) + rare_calc(v);\n}}\n"
                    "}}  // namespace fanin\n",
                    i));
            cdb += std::format(
                "  {{\n    \"directory\": \".\",\n    \"file\": "
                "\"src/{0}.cpp\",\n    \"command\": \"c++ -std=c++23 -I . -I "
                "inc -I X:/ccg-fake/toolchain/include/c++/v1 -I "
                "X:/ccg-fake/toolchain/include -DFANIN_EXTRA -c src/{0}.cpp -o "
                "{0}.o\"\n  }}",
                name);
            cdb += (i + 1 < hold_count) ? ",\n" : "\n";
        }
        cdb += "]\n";
        write_file(tree / "compile_commands.json", cdb);
    }

    void equiv_fanin_defer_converge(R& r)
    {
        constexpr int        fan_count = 60;
        constexpr int        hold_count = 8;
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "fanin-defer"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fanin_corpus(tree, fan_count, hold_count);

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "fanin baseline indexes full and clean");
        const std::int64_t vd_base = [&]
        {
            db::GraphStore  store{db_inc.string()};
            const db::Stats st = db::stats(store);
            return st.edges_by_type[static_cast<std::size_t>(
                db::EdgeType::VirtualDispatch)];
        }();
        cg::test::check(
            r,
            first.dispatch_edges > 0 && vd_base > 0,
            std::format(
                "fanin baseline has dispatch edges ({})",
                first.dispatch_edges));

        append_file(
            tree / "inc" / "shared.h",
            "\n// fanin defer/converge regression marker\n");

        // `ccg update <shared.h>` 的快速批参数面：种子强制脏 + 派发延迟。
        const std::string cdb = (tree / "compile_commands.json").string();
        const auto        commands = cg::clang::load(cdb, {});
        const fs::path    db_fast = base / "fast.db";
        // db_fast 从基线库拷贝起步，等价于对同一已索引库跑编辑批（树本体
        // 已带标记，快速批对着它跑）。
        std::error_code cp_ec;
        fs::copy_file(db_inc, db_fast, cp_ec);
        cg::test::check(r, !cp_ec, "fanin fast-batch db seeded from baseline");
        {
            db::GraphStore          store{db_fast.string()};
            cg::graph::IndexOptions opt;
            opt.roots = {cg::util::norm_path(tree.generic_string())};
            opt.progress = false;
            opt.compile_db_path = cdb;
            opt.db_path = db_fast.string();
            opt.seed_files = {
                cg::util::norm_path((tree / "inc" / "shared.h").string())};
            opt.defer_dispatch = true;
            cg::graph::Indexer            indexer{store, std::move(opt)};
            const cg::graph::IndexSummary fast = indexer.run(commands);
            cg::test::check(
                r,
                fast.mode == "incremental" && fast.failed == 0
                    && fast.stale == fan_count,
                std::format(
                    "fanin fast batch reparses the fan TUs "
                    "(mode {}, stale {}, failed {})",
                    fast.mode,
                    fast.stale,
                    fast.failed));
            const auto stale_meta = store.meta("dispatch_stale");
            cg::test::check(
                r,
                stale_meta.has_value() && fast.dispatch_stale_files > 0,
                "fanin fast batch leaves the dispatch_stale mark");
            const db::Stats st = db::stats(store);
            cg::test::check(
                r,
                st.edges_by_type[static_cast<std::size_t>(
                    db::EdgeType::VirtualDispatch)]
                    == 0,
                "fanin fast batch erases dirty-file vd edges");
            const auto dropped = store.meta("edges_unresolved_dropped");
            cg::test::check(
                r,
                dropped.has_value()
                    && dropped == std::to_string(fast.unresolved),
                "fanin fast batch persists edges_unresolved_dropped == "
                "sum.unresolved");
        }

        // `ccg update --drain` 的收敛尾部：converge_dispatch。
        {
            db::GraphStore          store{db_fast.string()};
            cg::graph::IndexOptions conv_opt;
            conv_opt.roots = {cg::util::norm_path(tree.generic_string())};
            conv_opt.progress = false;
            conv_opt.db_path = db_fast.string();
            const cg::graph::IndexSummary conv =
                cg::graph::converge_dispatch(store, conv_opt);
            cg::test::check(
                r,
                !store.meta("dispatch_stale").has_value()
                    && !store.meta("dispatch_stale_files").has_value(),
                "fanin converge clears both stale marks");
            const db::Stats    st = db::stats(store);
            const std::int64_t vd_now =
                st.edges_by_type[static_cast<std::size_t>(
                    db::EdgeType::VirtualDispatch)];
            cg::test::check(
                r,
                vd_now == vd_base,
                std::format(
                    "fanin converge restores vd edges "
                    "({} -> {}, base {})",
                    std::int64_t{0},
                    vd_now,
                    vd_base));
            cg::test::check(
                r,
                conv.dispatch_edges == first.dispatch_edges,
                std::format(
                    "fanin converge dispatch edges match the "
                    "full baseline ({} vs {})",
                    conv.dispatch_edges,
                    first.dispatch_edges));
            cg::test::check(
                r,
                store.meta("edges_unresolved_dropped").value_or("?") == "0",
                "fanin converge zeroes edges_unresolved_dropped");
        }

        // 全量参照 + 行级等价（含 occurrences）。
        const fs::path tree2 = base / "tree-ref";
        copy_tree(tree, tree2);
        const fs::path                db_full = base / "ref.db";
        const cg::graph::IndexSummary fresh = index_tree(tree2, db_full);
        cg::test::check(
            r,
            fresh.failed == 0,
            "fanin full reference run is clean");
        expect_equal(
            r,
            db_fast,
            db_full,
            "fanin-defer-converge",
            cg::util::norm_path(tree.generic_string()),
            cg::util::norm_path(tree2.generic_string()));
    }

    const cg::test::Registrar reg_fanin{
        "incr.equiv.fanin_defer_converge",
        &equiv_fanin_defer_converge};

    /**
     * @brief 判断归一化边集中是否存在目标键含 dst_substr 的虚派发边。
     */
    [[nodiscard]]
    auto has_vd_edge_to(const Normalized& norm, std::string_view dst_substr)
        -> bool
    {
        const std::string kind = std::format(
            " | {} | ",
            static_cast<int>(db::EdgeType::VirtualDispatch));
        for (const std::string& e : norm.edges)
        {
            const std::size_t arrow = e.find(" -> ");
            const std::size_t sep = e.find(kind);
            if (arrow != std::string::npos && sep != std::string::npos
                && sep >= arrow + 4)
            {
                const std::string_view dst{
                    e.data() + arrow + 4,
                    sep - (arrow + 4)};
                if (dst.find(dst_substr) != std::string_view::npos)
                {
                    return true;
                }
            }
        }
        return false;
    }

    /**
     * @brief 延迟批改过文件并删掉一个文件后，不跑收敛批、直接跑一个普通的
     *        非延迟批：快照命中且把滞后名单里的存活文件并入脏文件集重建槽
     *        与派发边、跳过已抹除路径不重建文件行，结果与全量参照逐行相同。
     */
    void equiv_defer_then_plain_batch(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "defer-then-plain"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        std::error_code ec;
        fs::create_directories(tree, ec);
        write_file(
            tree / "iface.h",
            "#pragma once\nnamespace dtp {\nstruct Base {\n"
            "    virtual int run() = 0;\n"
            "    virtual ~Base() = default;\n};\n"
            "struct ImplA : Base {\n"
            "    int run() override { return 1; }\n};\n"
            "struct ImplB : Base {\n"
            "    int run() override { return 2; }\n};\n"
            "} // namespace dtp\n");
        write_file(
            tree / "a.cpp",
            "#include \"iface.h\"\nnamespace dtp {\n"
            "int invoke(Base* p) { return p->run(); }\n"
            "int drive() { ImplA a; return invoke(&a); }\n"
            "} // namespace dtp\n");
        write_file(tree / "b.cpp", "int helper() { return 10; }\n");
        write_file(tree / "c.cpp", "int doomed_helper() { return 99; }\n");
        write_cdb_listing(tree, {"a.cpp", "b.cpp", "c.cpp"});

        const fs::path    db_inc = base / "inc.db";
        const std::string strip = cg::util::norm_path(tree.generic_string());
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0
                && first.dispatch_edges > 0,
            "defer-then-plain baseline indexes full with dispatch edges");
        {
            const Normalized base_norm = normalize(db_inc, strip);
            cg::test::check(
                r,
                has_vd_edge_to(base_norm, "dtp::ImplA|run")
                    && !has_vd_edge_to(base_norm, "dtp::ImplB|run"),
                "baseline dispatches to ImplA::run only");
        }

        // 延迟批：改 a.cpp 的动态类型源为 ImplB（继承关系不变；额外带一行
        // 注释改变文件长度，避免与首轮落在同一文件系统时间刻度时被 stat 快
        // 路径跳过），并移除 c.cpp。
        write_file(
            tree / "a.cpp",
            "#include \"iface.h\"\n// deferred batch switches target to ImplB\n"
            "namespace dtp {\n"
            "int invoke(Base* p) { return p->run(); }\n"
            "int drive() { ImplB b; return invoke(&b); }\n"
            "} // namespace dtp\n");
        (void)fs::remove(tree / "c.cpp", ec);
        write_cdb_listing(tree, {"a.cpp", "b.cpp"});
        const cg::graph::IndexSummary deferred =
            index_tree(tree, db_inc, {.defer_dispatch = true});
        cg::test::check(
            r,
            deferred.mode == "incremental" && deferred.failed == 0
                && deferred.stale == 1 && deferred.purged_files == 1,
            std::format(
                "deferred batch reparses a.cpp and purges c.cpp (mode {}, "
                "failed {}, stale {}, purged {})",
                deferred.mode,
                deferred.failed,
                deferred.stale,
                deferred.purged_files));
        cg::test::check(
            r,
            meta_value(db_inc, "dispatch_stale").has_value()
                && meta_value(db_inc, "dispatch_stale_files").has_value(),
            "deferred batch marks dispatch_stale and dispatch_stale_files");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                virtual_dispatch_count(store) == 0,
                "deferred batch erases dirty vd edges");
        }

        // 不跑收敛批，只改无关的 b.cpp 后直接跑一个普通的非延迟批。
        append_file(tree / "b.cpp", "\n// plain batch edit\n");
        const cg::graph::IndexSummary plain = index_tree(tree, db_inc);
        cg::test::check(
            r,
            plain.mode == "incremental" && plain.failed == 0 && plain.stale == 1
                && plain.dispatch_edges > 0,
            std::format(
                "plain batch after deferred batch converges (mode {}, failed "
                "{}, stale {}, vd {})",
                plain.mode,
                plain.failed,
                plain.stale,
                plain.dispatch_edges));
        cg::test::check(
            r,
            !meta_value(db_inc, "dispatch_stale").has_value()
                && !meta_value(db_inc, "dispatch_stale_files").has_value(),
            "plain batch clears dispatch_stale and dispatch_stale_files");
        cg::test::check(
            r,
            meta_value(db_inc, "analysis_snap_state").value_or("?") == "hit",
            std::format(
                "plain batch restores via snapshot hit (got {})",
                meta_value(db_inc, "analysis_snap_state").value_or("?")));
        cg::test::check(
            r,
            !db_has_file_suffix(db_inc, "c.cpp"),
            "plain batch does not resurrect erased c.cpp from "
            "dispatch_stale_files");
        {
            const Normalized after_norm = normalize(db_inc, strip);
            cg::test::check(
                r,
                !has_vd_edge_to(after_norm, "dtp::ImplA|run")
                    && has_vd_edge_to(after_norm, "dtp::ImplB|run"),
                "plain batch rebuilds a.cpp slots and dispatches to "
                "ImplB::run");
        }
        compare_full_reference_with(
            r,
            base,
            tree,
            db_inc,
            "defer-then-plain",
            "full",
            [&](const FullReference& ref)
            {
                const std::string strip_ref =
                    cg::util::norm_path(ref.tree.generic_string());
                cg::test::check(
                    r,
                    same_facts(
                        analysis_facts(db_inc, strip),
                        analysis_facts(ref.db, strip_ref)),
                    "defer-then-plain analysis slots and sites match full "
                    "reference");
            });
    }

    const cg::test::Registrar reg_defer_then_plain{
        "incr.equiv.defer_then_plain_batch",
        &equiv_defer_then_plain_batch};

    // -------------------------------------------- 特化净增批升级等价
    // ----------
    //
    // hierarchy_digest 覆盖 Specializes（特化覆盖补齐）后的端到端边级比对：
    // 编辑只净增一个显式全特化（extends/overrides 边集一字不动），
    // 批内摘要翻转必须走 escalation 整类清空重建；重建后的增量库
    // 与编辑后树的从零全量库逐边一致。摘要若漏看特化（修复前形态），
    // 增量批会带着过期继承图静默通过，派发边与全量库分叉，此用例红。

    void equiv_spec_escalation_edges(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "spec-escalation"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        std::error_code ec;
        fs::copy_file(
            fs::path{std::string_view{dispatch_fixture_dir}}
                / "spec-digest-flip" / "main.cpp",
            tree / "main.cpp",
            ec);
        cg::test::check(r, !ec, "spec-escalation corpus seeded");
        write_file(
            tree / "compile_commands.json",
            "[\n  {\n    \"directory\": \".\",\n    \"file\": "
            "\"main.cpp\",\n    \"command\": \"c++ -std=c++23 -I . -I "
            "X:/ccg-fake/toolchain/include/c++/v1 -I "
            "X:/ccg-fake/toolchain/include -c main.cpp -o main.o\"\n  "
            "}\n]\n");

        const fs::path db_inc = base / "inc.db";
        {
            const cg::graph::IndexSummary first = index_tree(tree, db_inc);
            cg::test::check(
                r,
                first.mode == "full" && first.failed == 0,
                "spec-escalation baseline indexes full and clean");
        }
        std::optional<std::string> digest_before;
        {
            db::GraphStore store{db_inc.string()};
            digest_before = store.meta("analysis_hierarchy_digest");
            const db::Stats st = db::stats(store);
            cg::test::check(
                r,
                digest_before.has_value()
                    && st.edges_by_type[static_cast<std::size_t>(
                           db::EdgeType::Specializes)]
                           > 0,
                "spec-escalation baseline has specialization edges");
        }

        append_file(
            tree / "main.cpp",
            "\n// digest-flip edit: new explicit specialization; "
            "extends/overrides stay untouched.\ntemplate <>\nstruct "
            "Box<char>\n{\n    int describe() const { return 3; }\n};\n"
            "namespace {\nint use_char_box()\n{\n    Box<char> box;\n   "
            " return box.describe();\n}\n}  // namespace\n");

        {
            const cg::graph::IndexSummary second = index_tree(tree, db_inc);
            cg::test::check(
                r,
                second.mode == "incremental" && second.failed == 0,
                std::format(
                    "spec-escalation edit batch runs incremental and clean "
                    "(mode {}, failed {})",
                    second.mode,
                    second.failed));
        }
        {
            db::GraphStore store{db_inc.string()};
            const auto digest_after = store.meta("analysis_hierarchy_digest");
            cg::test::check(
                r,
                digest_before.has_value() && digest_after.has_value()
                    && *digest_before != *digest_after,
                "spec-escalation edit flips the hierarchy digest (batch "
                "walked the escalation path)");
        }

        // 全量参照尾：编辑后树从零全量索引，与升级重建后的增量库
        // 逐边比对（符号/边/包含/导入/文件五投影）。
        compare_full_reference(r, base, tree, db_inc, "spec-escalation");
    }

    const cg::test::Registrar reg_spec_escalation{
        "incr.equiv.spec_escalation_edges",
        &equiv_spec_escalation_edges};

    // -------------------------------------------- 静态判证列幂等门 ----------
    //
    // receiver_static 分列后的端到端幂等门：伪造 hierarchy digest 翻转
    // 触发 escalation 整类清空重建（第二次全量形态重解析），全部站点在
    // 上轮写回的披露并集在场的情况下重解析——vd 边数、收窄命中面与
    // receiver_static 行集必须与首轮全量逐值相等。修复前装载把
    // receiver_types 并集反读当静态面，COM 根层收窄整族失效，二轮边数
    // 膨胀（大库 15,176 -> 18,849 的小语料同构形态）。

    [[nodiscard]]
    auto receiver_static_rows(db::GraphStore& store) -> std::vector<std::string>
    {
        std::vector<std::string> rows;
        for (const db::CallSiteRow& cs : db::all_call_sites(store))
        {
            rows.push_back(
                std::format(
                    "{}:{}:{} -> {}",
                    cs.callee_name,
                    cs.line,
                    cs.col,
                    cs.receiver_static));
        }
        std::ranges::sort(rows);
        return rows;
    }

    void equiv_receiver_static_idempotent_reparse(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "receiver-static"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        std::error_code ec;
        fs::copy_file(
            fs::path{std::string_view{dispatch_fixture_dir}} / "recv-scope"
                / "main.cpp",
            tree / "main.cpp",
            ec);
        // 第二 TU 只为承载二轮编辑：它的站点行被 parse 重插时两列同回
        // 首写形态——污染装载面只存在于"未被重插的 TU"（main.cpp 的
        // 虚站点保持上一轮写回的披露并集），单 TU 语料看不见本门。
        write_file(
            tree / "probe.cpp",
            "int untouched_probe() { return 42; }\n");
        cg::test::check(r, !ec, "receiver-static corpus seeded");
        write_file(
            tree / "compile_commands.json",
            "[\n  {\n    \"directory\": \".\",\n    \"file\": "
            "\"main.cpp\",\n    \"command\": \"c++ -std=c++23 -I . -I "
            "X:/ccg-fake/toolchain/include/c++/v1 -I "
            "X:/ccg-fake/toolchain/include -c main.cpp -o main.o\"\n  "
            "},\n  {\n    \"directory\": \".\",\n    \"file\": "
            "\"probe.cpp\",\n    \"command\": \"c++ -std=c++23 -I . -I "
            "X:/ccg-fake/toolchain/include/c++/v1 -I "
            "X:/ccg-fake/toolchain/include -c probe.cpp -o probe.o\"\n  "
            "}\n]\n");

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "receiver-static baseline indexes full and clean");

        std::int64_t             vd_first = 0;
        std::int64_t             narrowed_first = 0;
        std::vector<std::string> static_first;
        {
            db::GraphStore store{db_inc.string()};
            vd_first = virtual_dispatch_count(store);
            narrowed_first = narrowed_site_count(store);
            static_first = receiver_static_rows(store);
        }
        cg::test::check(
            r,
            vd_first > 0 && narrowed_first > 0,
            std::format(
                "receiver-static baseline has dispatch edges and narrowed "
                "sites (vd {}, narrowed {})",
                vd_first,
                narrowed_first));

        // 伪造 digest 翻转（清空库内摘要）+ 真实编辑：批内摘要比对必翻
        // -> escalation 整类清空 + 全站点重解析。
        {
            db::GraphStore store{db_inc.string()};
            store.set_meta("analysis_hierarchy_digest", "");
        }
        append_file(
            tree / "probe.cpp",
            "\n// receiver-static idempotence probe\n");
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0,
            std::format(
                "receiver-static reparse batch runs incremental and clean "
                "(mode {}, failed {})",
                second.mode,
                second.failed));
        // 防恒绿门：伪造翻转若未真正走到 escalation（派发边整类清空 +
        // 全站点决议重做），下方全部"逐值不变"断言会在什么都没发生的
        // 二轮上平凡通过——dispatch_escalations 大于零钉住升级腿确实
        // 走过（rounds/work_items 只量传播固定点，本语料收敛态下升级
        // 批也恒为 1 轮 0 工作项，实测不具判别力）。
        cg::test::check(
            r,
            second.dispatch_escalations > 0,
            std::format(
                "the escalation reparse truly re-runs the analysis face "
                "(escalation batches {}, rounds {}, work items {})",
                second.dispatch_escalations,
                second.analysis_rounds,
                second.analysis_work_items));

        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                virtual_dispatch_count(store) == vd_first,
                std::format(
                    "the escalation reparse is edge-idempotent (vd {} -> "
                    "{}, first {})",
                    vd_first,
                    virtual_dispatch_count(store),
                    vd_first));
            cg::test::check(
                r,
                narrowed_site_count(store) == narrowed_first,
                std::format(
                    "the narrowing face survives the reparse ({} -> {})",
                    narrowed_first,
                    narrowed_site_count(store)));
            cg::test::check(
                r,
                receiver_static_rows(store) == static_first,
                "receiver_static rows are byte-identical across the "
                "reparse");
            // 污染面确实在场：IPic 站点的披露列仍含界外动态类型——幂等
            // 是穿过污染面保持的，不是污染面消失造成的。
            bool union_face = false;
            for (const db::CallSiteRow& cs : db::all_call_sites(store))
            {
                if (cs.callee_name == "Release"
                    && cs.receiver_static.find("|IPic|") != std::string::npos
                    && cs.receiver_types.find("|ToneA|") != std::string::npos)
                {
                    union_face = true;
                }
            }
            cg::test::check(
                r,
                union_face,
                "the disclosure column still widens past the static face");
        }
    }

    const cg::test::Registrar reg_recv_static_idem{
        "incr.equiv.receiver_static_idempotent_reparse",
        &equiv_receiver_static_idempotent_reparse};

    // -------------------------------------------- 可达性清扫快路径 ----------
    //
    // 无删除且无包含行净减少的提交批整场跳过全局可达性清扫
    // （不读全表、不走不可达判定）。快路径与强制全量清扫
    // （CCG_TEST_DISABLE_SWEEP_FASTPATH=1 对照臂）在无删除批上
    // 必须产出同一库终态；有删除的批（删文件/改包含/模拟移动、
    // 三种删除来源各自）必须照走全量清扫且结果正确。

    // 等价测试：无删除批（单文件体编辑）跳过清扫后的库终态 ==
    // 强制全量清扫的库终态 == 编辑后树的从零全量参照（三方对照）。
    void equiv_sweep_fastpath_skips_clean(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "sweep-fast"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path db_fast = base / "fast.db";
        const fs::path db_full = base / "forced.db";
        for (const fs::path& db : {db_fast, db_full})
        {
            const cg::graph::IndexSummary first = index_tree(tree, db);
            cg::test::check(
                r,
                first.mode == "full" && first.failed == 0,
                "sweep-fast baseline indexes full and clean");
        }

        // 单文件体编辑：main.cpp 顶部插一行注释——无删除、无包含行变化。
        {
            const fs::path    victim = tree / "main.cpp";
            std::string       text = read_file(victim);
            const std::size_t at = text.find("int main()");
            cg::test::check(
                r,
                at != std::string::npos,
                "sweep-fast anchor found");
            if (at == std::string::npos)
            {
                return;
            }
            write_file(victim, text.insert(at, "// sweep-fast probe\n"));
        }

        const cg::graph::IndexSummary run_fast = index_tree(tree, db_fast);
        cg::test::check(
            r,
            run_fast.mode == "incremental" && run_fast.stale >= 1
                && run_fast.purged_files == 0
                && run_fast.reachability_sweeps_skipped == 1,
            std::format(
                "sweep-fast arm skips the sweep on a "
                "no-deletion batch (mode {}, stale {}, "
                "purged {}, skipped {})",
                run_fast.mode,
                run_fast.stale,
                run_fast.purged_files,
                run_fast.reachability_sweeps_skipped));

        const cg::test::EnvScope knob{"CCG_TEST_DISABLE_SWEEP_FASTPATH"};
        knob.set("1");
        const cg::graph::IndexSummary run_forced = index_tree(tree, db_full);
        cg::test::check(
            r,
            run_forced.mode == "incremental"
                && run_forced.stale == run_fast.stale
                && run_forced.purged_files == 0
                && run_forced.reachability_sweeps_skipped == 0,
            std::format(
                "forced-sweep arm runs the full sweep and "
                "purges nothing (mode {}, stale {}, purged "
                "{}, skipped {})",
                run_forced.mode,
                run_forced.stale,
                run_forced.purged_files,
                run_forced.reachability_sweeps_skipped));

        // 两臂库终态逐投影一致（同一树，无 strip 换名）。
        expect_equal(
            r,
            db_fast,
            db_full,
            "sweep-fast-two-arm",
            cg::util::norm_path(tree.generic_string()),
            cg::util::norm_path(tree.generic_string()));
        // 对编辑后树的从零全量参照也一致（第三方）。
        compare_full_reference(r, base, tree, db_fast, "sweep-fast");
    }

    // 有删除的批照走全量清扫：删文件（磁盘消失+引用移除）。
    void sweep_fastpath_deleted_file(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "sweep-del"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path db_file = base / "ccg.db";
        (void)index_tree(tree, db_file);

        // 删 core/vec.hpp（磁盘消失）并移除 main.cpp 的 include 与使用。
        std::error_code ec;
        fs::remove(tree / "core" / "vec.hpp", ec);
        const fs::path victim = tree / "main.cpp";
        std::string    text = read_file(victim);
        replace_anchor(
            r,
            "sweep-del anchor found",
            text,
            "#include \"core/vec.hpp\"\n",
            "");
        replace_anchor(
            r,
            "sweep-del anchor found",
            text,
            "    const core::Vec3 up{1.0, 2.0, 3.0};\n",
            "");
        replace_anchor(
            r,
            "sweep-del anchor found",
            text,
            "    const core::Vec3 blended = up.scaled(2.0) + up * 0.5 + 0.25 * up;\n",
            "");
        replace_anchor(
            r,
            "sweep-del anchor found",
            text,
            "return (ticks > 0 && blended.length() > 0.0 && st.levels > 0) ? 0 : 1;",
            "return (ticks > 0 && st.levels > 0) ? 0 : 1;");
        write_file(victim, text);

        const cg::graph::IndexSummary second = index_tree(tree, db_file);
        bool                          vec_gone = true;
        {
            db::GraphStore store{db_file.string()};
            for (const db::FileRow& fr : db::all_files(store))
            {
                if (fr.path.ends_with("core/vec.hpp"))
                {
                    vec_gone = false;
                }
            }
        }
        cg::test::check(
            r,
            second.failed == 0 && second.purged_files == 1
                && second.reachability_sweeps_skipped == 0 && vec_gone,
            std::format(
                "deleted file batch runs the full sweep and "
                "purges the row (failed {}, purged {}, "
                "skipped {}, vec.hpp swept: {})",
                second.failed,
                second.purged_files,
                second.reachability_sweeps_skipped,
                vec_gone));
    }

    // 有删除的批照走全量清扫：改包含（仅移除 include 与使用，文件保留）。
    void sweep_fastpath_include_removed(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "sweep-inc"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path db_file = base / "ccg.db";
        (void)index_tree(tree, db_file);

        const fs::path victim = tree / "main.cpp";
        std::string    text = read_file(victim);
        replace_anchor(
            r,
            "sweep-inc anchor found",
            text,
            "#include \"core/vec.hpp\"\n",
            "");
        replace_anchor(
            r,
            "sweep-inc anchor found",
            text,
            "    const core::Vec3 up{1.0, 2.0, 3.0};\n",
            "");
        replace_anchor(
            r,
            "sweep-inc anchor found",
            text,
            "    const core::Vec3 blended = up.scaled(2.0) + up * 0.5 + 0.25 * up;\n",
            "");
        replace_anchor(
            r,
            "sweep-inc anchor found",
            text,
            "return (ticks > 0 && blended.length() > 0.0 && st.levels > 0) ? 0 : 1;",
            "return (ticks > 0 && st.levels > 0) ? 0 : 1;");
        write_file(victim, text);

        const cg::graph::IndexSummary second = index_tree(tree, db_file);
        cg::test::check(
            r,
            second.failed == 0 && second.purged_files == 1
                && second.reachability_sweeps_skipped == 0,
            std::format(
                "include-removed batch runs the full sweep "
                "(failed {}, purged {}, skipped {})",
                second.failed,
                second.purged_files,
                second.reachability_sweeps_skipped));
    }

    // 有删除的批照走全量清扫：模拟移动（旧路径消失 + 新路径出现 + 包含改写）。
    void sweep_fastpath_simulated_move(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "sweep-move"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path db_file = base / "ccg.db";
        (void)index_tree(tree, db_file);

        // core/vec.hpp -> core/vectwo.hpp（内容不动，include 拼写改写）。
        std::error_code ec;
        const fs::path  old_hpp = tree / "core" / "vec.hpp";
        const fs::path  new_hpp = tree / "core" / "vectwo.hpp";
        fs::rename(old_hpp, new_hpp, ec);
        cg::test::check(r, !ec, "sweep-move rename succeeds");
        if (ec)
        {
            return;
        }
        const fs::path    victim = tree / "main.cpp";
        std::string       text = read_file(victim);
        const std::size_t at = text.find("#include \"core/vec.hpp\"");
        cg::test::check(r, at != std::string::npos, "sweep-move anchor found");
        if (at == std::string::npos)
        {
            return;
        }
        text.replace(
            at,
            std::string_view{"#include \"core/vec.hpp\""}.size(),
            "#include \"core/vectwo.hpp\"");
        write_file(victim, text);

        const cg::graph::IndexSummary second = index_tree(tree, db_file);
        bool                          old_gone = true;
        bool                          new_present = false;
        {
            db::GraphStore store{db_file.string()};
            for (const db::FileRow& fr : db::all_files(store))
            {
                if (fr.path.ends_with("core/vec.hpp"))
                {
                    old_gone = false;
                }
                if (fr.path.ends_with("core/vectwo.hpp"))
                {
                    new_present = true;
                }
            }
        }
        cg::test::check(
            r,
            second.failed == 0 && second.purged_files == 1
                && second.reachability_sweeps_skipped == 0 && old_gone
                && new_present,
            std::format(
                "simulated move runs the full sweep and "
                "retires the old row (failed {}, purged {}, "
                "skipped {}, old swept: {}, new present: {})",
                second.failed,
                second.purged_files,
                second.reachability_sweeps_skipped,
                old_gone,
                new_present));
    }

    // 三种删除来源的针对性测试：每种来源在场 → 不跳过。
    // ① 变更集的删除/失踪主文件（missing_fids）。
    void sweep_fastpath_source_missing_main(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "sweep-src-miss"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path db_file = base / "ccg.db";
        (void)index_tree(tree, db_file);

        // 主文件从磁盘消失，编译数据库条目保留 → p.missing → missing_fids。
        std::error_code ec;
        fs::remove(tree / "strategy" / "momentum.cpp", ec);
        const cg::graph::IndexSummary second = index_tree(tree, db_file);
        bool                          row_kept = false;
        {
            db::GraphStore store{db_file.string()};
            for (const db::FileRow& fr : db::all_files(store))
            {
                if (fr.path.ends_with("strategy/momentum.cpp"))
                {
                    row_kept = true;
                }
            }
        }
        cg::test::check(
            r,
            second.reachability_sweeps_skipped == 0 && row_kept,
            std::format(
                "missing-main batch runs the full sweep "
                "(skipped {}, row kept: {})",
                second.reachability_sweeps_skipped,
                row_kept));
    }

    // ② 新鲜度扫描发现的文件消失/离开编译库（抹除集 erased）。
    void sweep_fastpath_source_entry_left(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "sweep-src-left"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path db_file = base / "ccg.db";
        (void)index_tree(tree, db_file);

        // 条目离开编译数据库（文件保留在盘上）→ 源文件无人包含 → 抹除集。
        const fs::path cdb = tree / "compile_commands.json";
        write_file(cdb, drop_db_entry(read_file(cdb), "momentum.cpp"));
        const cg::graph::IndexSummary second = index_tree(tree, db_file);
        bool                          row_gone = true;
        {
            db::GraphStore store{db_file.string()};
            for (const db::FileRow& fr : db::all_files(store))
            {
                if (fr.path.ends_with("strategy/momentum.cpp"))
                {
                    row_gone = false;
                }
            }
        }
        cg::test::check(
            r,
            second.reachability_sweeps_skipped == 0 && second.purged_files == 1
                && row_gone,
            std::format(
                "entry-left batch runs the full sweep and "
                "purges the retired main (skipped {}, purged "
                "{}, row gone: {})",
                second.reachability_sweeps_skipped,
                second.purged_files,
                row_gone));
    }

    // ③ 本批清除逻辑产生的行删除：全败清除（all_failed_fids 的 purge）
    //    与重写覆盖差（改包含形态，见 sweep_fastpath_include_removed）。
    void sweep_fastpath_source_all_failed(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "sweep-src-fail"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        copy_tree(fs::path{std::string_view{fixture_dir}}, tree);
        const fs::path db_file = base / "ccg.db";
        (void)index_tree(tree, db_file);

        // 破坏专属头（文件保留在盘上、内容注入语法错误）→ 观察者 TU
        // 全败 → all_failed_fids 的 purge 产生行删除。
        const fs::path victim = tree / "strategy" / "momentum.hpp";
        append_file(victim, "\nnamespace incr_broken {\nthis is not c++;\n}\n");
        const cg::graph::IndexSummary second = index_tree(tree, db_file);
        cg::test::check(
            r,
            second.failed >= 1 && second.reachability_sweeps_skipped == 0,
            std::format(
                "all-failed batch runs the full sweep "
                "(failed {}, skipped {})",
                second.failed,
                second.reachability_sweeps_skipped));
    }

    const cg::test::Registrar reg_sweepfast{
        "incr.equiv.sweep_fastpath_skips_clean",
        &equiv_sweep_fastpath_skips_clean};
    const cg::test::Registrar reg_sweepdelfile{
        "incr.sweep_fastpath.deleted_file",
        &sweep_fastpath_deleted_file};
    const cg::test::Registrar reg_sweepdelinc{
        "incr.sweep_fastpath.include_removed",
        &sweep_fastpath_include_removed};
    const cg::test::Registrar reg_sweepmove{
        "incr.sweep_fastpath.simulated_move",
        &sweep_fastpath_simulated_move};
    const cg::test::Registrar reg_sweepsrcmiss{
        "incr.sweep_fastpath.source_missing_main",
        &sweep_fastpath_source_missing_main};
    const cg::test::Registrar reg_sweepsrcleft{
        "incr.sweep_fastpath.source_entry_left",
        &sweep_fastpath_source_entry_left};
    const cg::test::Registrar reg_sweepsrcfail{
        "incr.sweep_fastpath.source_all_failed",
        &sweep_fastpath_source_all_failed};

    // ---------------------- import 闭包（modules 语料） ----------------------
    //
    // sample2 是 #include 语料；modules 语料上"编辑被依赖方 -> 消费者重
    // 解析"的边是 import 而非 #include，包含闭包读不到它。这里的两个
    // 用例钉死：模块接口编辑后，import 它的消费 TU 进入重解析闭包，且
    // 增量库与从零全量重建逐位等价。

    // 迷你模块夹具：一个接口单元 + 一个 import 它的经典消费 TU。
    // 两个导出函数中 api_dropped 是编辑对象（场景一删它——消费 TU 不
    // 使用；场景二删 api_used——消费 TU 立即解析失败）。
    //
    // @internal compile db 里一律写绝对路径：自建链对记录命令的文件字段
    // 按"root + 相对路径"拼工作路径，相对拼写会被拼出嵌套路径而误判
    // 盘缺（真实 CMake 数据库总是绝对路径）。
    void write_module_fixture(const fs::path& tree)
    {
        std::error_code ec;
        fs::create_directories(tree, ec);
        write_file(
            tree / "api.ixx",
            "export module inclosure.api;\n"
            "export inline int api_used() { return 1; }\n"
            "export inline int api_dropped() { return 2; }\n");
        write_file(
            tree / "use.cpp",
            "import inclosure.api;\n"
            "int consumer_entry() { return api_used(); }\n");
        std::error_code   abs_ec;
        const fs::path    abs = fs::absolute(tree, abs_ec).lexically_normal();
        const std::string t = cg::util::norm_path(abs.generic_string());
        write_file(
            tree / "compile_commands.json",
            std::format(
                "[\n"
                " {{\"directory\": \"{}\", \"arguments\": [\"clang++\", "
                "\"-std=c++20\", \"-c\", \"{}/api.ixx\"], \"file\": "
                "\"{}/api.ixx\"}},\n"
                " {{\"directory\": \"{}\", \"arguments\": [\"clang++\", "
                "\"-std=c++20\", \"-c\", \"{}/use.cpp\"], \"file\": "
                "\"{}/use.cpp\"}}\n"
                "]\n",
                t,
                t,
                t,
                t,
                t,
                t));
    }

    /**
     * @brief 模块树的索引入口（拿回 IndexSummary 供 stale 断言）。
     *
     * @internal 与 sample2 用例的 index_tree 不同：模块 TU 的解析命令必须
     * 先经 CLI 主干的 resolve_loaded_commands——route_db_module_tus 的
     * 自建链在那里生产 BMI、给消费者附着 module_feeds 投喂、给接口单元
     * 归属 module_output，而 import 闭包接边所依赖的正是这两面命令事实。
     * 直连 Indexer::run 的裸命令没有投喂面，模块 TU 无从解析。路径一律
     * 绝对化：自建链的 clang 子进程与 BMI 缓存路径不依赖进程 cwd，而
     * 相对拼写的 cdb 文件字段会被按 root 再拼一层而误判盘缺。
     */
    [[nodiscard]]
    auto index_module_tree(const fs::path& tree, const fs::path& db_file)
        -> cg::graph::IndexSummary
    {
        std::error_code   abs_ec;
        const fs::path    abs = fs::absolute(tree, abs_ec).lexically_normal();
        const std::string cdb = (abs / "compile_commands.json").string();
        const std::string root = cg::util::norm_path(abs.generic_string());
        std::vector<cg::clang::CompileCommand> commands =
            cg::clang::load(cdb, std::vector<std::string>{root});
        cg::cli::Invocation inv = cg::cli::parse_args(
            std::vector<std::string>{
                "index",
                root,
                "--compile-commands",
                cdb,
                "--config",
                "module"});
        // BMI 自建缓存目录从 db 路径推导（run_index 在布局解析后挂的同
        // 一字段）：缓存放进本用例的 scratch，不污染真实配置目录。
        const std::string db_abs =
            fs::absolute(db_file, abs_ec).lexically_normal().generic_string();
        inv.db_path = db_abs;
        const cg::cli::detail::ResolvedCommands resolved =
            cg::cli::detail::resolve_loaded_commands(
                inv,
                {root},
                std::move(commands),
                {},
                cdb);
        db::GraphStore          store{db_abs};
        cg::graph::IndexOptions opt;
        opt.roots = {root};
        opt.compile_db_path = cdb;
        opt.db_path = db_abs;
        opt.progress = false;
        cg::graph::Indexer indexer{store, std::move(opt)};
        return indexer.run(resolved.commands);
    }

    // 模块 scratch 落系统临时目录（短路径）：自建链的 BMI 缓存路径 =
    // scratch + 引擎键 + 配置键 + pcm 名，按树内 scratch 的深度叠加后
    // 会恰好越过 260 字符的 Win32 路径上限，pcm 产物读回失败（产物侧
    // 的既有边界，与 import 闭包无关，见实施报告）。
    auto module_scratch(std::string_view name) -> cg::test::ScratchDir
    {
        return cg::test::ScratchDir{
            fs::temp_directory_path() / "ccg-incr-import-closure" / name};
    }

    void equiv_import_closure_consumer_reparsed(R& r)
    {
        cg::test::ScratchDir scratch = module_scratch("reparse");
        const fs::path&      base = scratch.base;
        const fs::path       tree = base / "tree";
        write_module_fixture(tree);

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_module_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            std::format(
                "[import-closure-reparse] baseline module index is full and "
                "clean (mode {}, failed {})",
                first.mode,
                first.failed));

        // 编辑接口的导出面：删掉消费 TU 不使用的 api_dropped。use.cpp
        // 的字节与指纹纹丝未动，#include 图上它与 api.ixx 之间没有任何
        // 边——把它拉进重解析批的唯一合法理由就是 import（modules 时代
        // 的包含）。构建系统同款级联：BMI 一变，全部 import 消费者重编。
        write_file(
            tree / "api.ixx",
            "export module inclosure.api;\n"
            "export inline int api_used() { return 1; }\n");
        const cg::graph::IndexSummary second = index_module_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0,
            std::format(
                "[import-closure-reparse] edit batch is incremental and "
                "clean (mode {}, failed {})",
                second.mode,
                second.failed));
        cg::test::check(
            r,
            second.stale >= 2,
            std::format(
                "[import-closure-reparse] the interface edit re-parses the "
                "import consumer too (stale {}, want >= 2: interface + "
                "consumer)",
                second.stale));

        // 增量库与从零全量重建逐位等价（clean 参照）。参照树重新走一遍
        // 夹具+同款编辑（cdb 内嵌绝对路径，复制树会指回原树）。
        const fs::path tree2 = base / "tree-full";
        write_module_fixture(tree2);
        write_file(
            tree2 / "api.ixx",
            "export module inclosure.api;\n"
            "export inline int api_used() { return 1; }\n");
        const fs::path                db_full = base / "full.db";
        const cg::graph::IndexSummary fresh = index_module_tree(tree2, db_full);
        cg::test::check(
            r,
            fresh.failed == 0,
            "[import-closure-reparse] full reference run is clean");
        expect_equal(
            r,
            db_inc,
            db_full,
            "import-closure-reparse",
            cg::util::norm_path(tree.generic_string()),
            cg::util::norm_path(tree2.generic_string()));
    }

    void equiv_import_closure_edit_matches_full(R& r)
    {
        cg::test::ScratchDir scratch = module_scratch("equivalence");
        const fs::path&      base = scratch.base;
        const fs::path       tree = base / "tree";
        write_module_fixture(tree);

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_module_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            std::format(
                "[import-closure-equivalence] baseline module index is full "
                "and clean (mode {}, failed {})",
                first.mode,
                first.failed));

        // 删掉消费 TU 正在调用的 api_used：接口自身仍可解析，消费 TU
        // 对未声明名字的使用是硬错误。增量批必须把消费 TU 拉进闭包、
        // 让它以与全量重建完全相同的方式失败——消费 TU 若被跳过，它的
        // 旧行（符号/调用边）就会留在增量库里，全量重建里它们根本不
        // 存在（parse-failed），增量库从此过期。
        write_file(
            tree / "api.ixx",
            "export module inclosure.api;\n"
            "export inline int api_dropped() { return 2; }\n");
        const cg::graph::IndexSummary second = index_module_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental",
            std::format(
                "[import-closure-equivalence] edit batch is incremental "
                "(mode {})",
                second.mode));
        cg::test::check(
            r,
            second.failed == 1,
            std::format(
                "[import-closure-equivalence] the re-parsed consumer fails "
                "on the removed export (failed {}, want 1)",
                second.failed));
        bool consumer_failed = false;
        {
            db::GraphStore store{db_inc.string()};
            for (const db::FileRow& fr : db::all_files(store))
            {
                if (fr.path.ends_with("use.cpp"))
                {
                    consumer_failed =
                        fr.status == cg::util::ParseStatus::Failed;
                }
            }
        }
        cg::test::check(
            r,
            consumer_failed,
            "[import-closure-equivalence] the consumer's file row is Failed "
            "in the incremental db (it really entered the parse batch)");

        // 失败也必须失败得一致：与全量重建逐位等价（两库的 consumer 均
        // 为 parse-failed；参照轮 failed==1 是本形状的预期，不走 clean
        // 口径）。参照树重新走一遍夹具+同款编辑。
        const fs::path tree2 = base / "tree-full";
        write_module_fixture(tree2);
        write_file(
            tree2 / "api.ixx",
            "export module inclosure.api;\n"
            "export inline int api_dropped() { return 2; }\n");
        const fs::path                db_full = base / "full.db";
        const cg::graph::IndexSummary fresh = index_module_tree(tree2, db_full);
        cg::test::check(
            r,
            fresh.failed == 1,
            std::format(
                "[import-closure-equivalence] full reference run fails the "
                "consumer exactly (failed {}, want 1)",
                fresh.failed));
        expect_equal(
            r,
            db_inc,
            db_full,
            "import-closure-equivalence",
            cg::util::norm_path(tree.generic_string()),
            cg::util::norm_path(tree2.generic_string()));
    }

    const cg::test::Registrar reg_importclosure_reparse{
        "incr.equiv.import_closure.consumer_reparsed_on_interface_edit",
        &equiv_import_closure_consumer_reparsed};
    const cg::test::Registrar reg_importclosure_equiv{
        "incr.equiv.import_closure.edit_matches_full_reindex",
        &equiv_import_closure_edit_matches_full};

    // CMake 形态声明 PCH 语料（target_precompile_headers 产出的 cdb 形态：
    // GNU 方言的 -emit-pch 生产者条目 + -include-pch 消费者条目 + -include
    // 包装伞头，消费者源文件零文本包含）的提交段回归。影子 PCH 的装载不
    // 重放伞头的包含预处理，伞头域（包装伞头与其包含的头）在 includes 表
    // 上零边——可达性清扫曾把它们误判不可达，行删除的级联把伞头闭包上的
    // 符号行一并带走，随后的贡献票发射引用死符号 id，提交事务以
    // FOREIGN KEY constraint failed 整批回滚。修复=伞头域进可达性种子
    // （消费者声明的强制包含头 + 本批符号写入面）。断言：影子规划成立、
    // 索引成功零失败、伞头符号与伞头域文件行全部入库。
    void declared_pch_cmake_corpus_commit(R& r)
    {
        if (cg::clang::driver_info().driver.empty())
        {
            cg::test::check(
                r,
                true,
                "declared PCH commit skipped: no clang driver");
            return;
        }
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "declared-pch-cmake"};
        // 绝对化语料根：影子 PCH 的复刻驱动器以绝对路径约定重放
        // producer argv（cdb 的 directory/file 也从它拼装），相对根
        // 会让影子构建在驱动器子进程的 cwd 上失配。
        const fs::path base = fs::absolute(scratch.base);
        write_file(
            base / "pch.h",
            "#pragma once\nstruct PchCommitMarker\n{\n    int id;\n};\n"
            "inline int pch_commit_answer()\n{\n    return 42;\n}\n");
        write_file(base / "umbrella.hxx", "#include \"pch.h\"\n");
        write_file(base / "pch_wrap.cxx", "#include \"umbrella.hxx\"\n");
        write_file(
            base / "main.cpp",
            "int main()\n{\n    PchCommitMarker m{1};\n"
            "    return m.id + pch_commit_answer() - 43;\n}\n");
        const std::string root = cg::util::norm_path(base.generic_string());
        const std::string db_text = std::format(
            "[{{\"directory\":\"{0}\",\"file\":\"{0}/pch_wrap.cxx\","
            "\"arguments\":[\"clang++\",\"-std=gnu++20\",\"-I\",\"{0}\","
            "\"-Xclang\",\"-emit-pch\",\"-Xclang\",\"-include\",\"-Xclang\","
            "\"{0}/umbrella.hxx\",\"-x\",\"c++-header\",\"-o\","
            "\"{0}/umbrella.hxx.pch\",\"-c\",\"{0}/pch_wrap.cxx\"]}},"
            "{{\"directory\":\"{0}\",\"file\":\"{0}/main.cpp\","
            "\"arguments\":[\"clang++\",\"-std=gnu++20\",\"-I\",\"{0}\","
            "\"-Xclang\",\"-include-pch\",\"-Xclang\","
            "\"{0}/umbrella.hxx.pch\",\"-Xclang\",\"-include\",\"-Xclang\","
            "\"{0}/umbrella.hxx\",\"-c\",\"{0}/main.cpp\",\"-o\","
            "\"{0}/main.o\"]}}]",
            root);
        write_file(base / "compile_commands.json", db_text);
        const std::string cdb_path = cg::util::norm_path(
            (base / "compile_commands.json").generic_string());

        const std::vector<cg::clang::CompileCommand> commands =
            cg::clang::load(cdb_path, {});
        cg::test::check(
            r,
            commands.size() == 2,
            std::format(
                "declared PCH corpus loads two entries (got {})",
                commands.size()));
        if (commands.size() != 2)
        {
            return;
        }
        cg::clang::PchOptions pch_opt;
        pch_opt.ccg_config_dir = root + "/.ccg/pchcommit";
        pch_opt.compile_db_path = cdb_path;
        const cg::clang::PchPlanResult planned =
            cg::clang::plan_pch(commands, commands, pch_opt);
        cg::test::check(
            r,
            planned.consumers == 1 && planned.producers_skipped == 1,
            std::format(
                "shadow plan holds for the corpus (consumers {}, producers "
                "skipped {}, text fallbacks {})",
                planned.consumers,
                planned.producers_skipped,
                planned.text_fallback));

        const fs::path          db_file = base / "ccg.db";
        db::GraphStore          store{db_file.string()};
        cg::graph::IndexOptions opt;
        opt.roots = {root};
        opt.compile_db_path = cdb_path;
        opt.db_path = db_file.string();
        cg::graph::Indexer      indexer{store, std::move(opt)};
        bool                    commit_blew = false;
        cg::graph::IndexSummary sum{};
        try
        {
            sum = indexer.run(planned.commands);
        }
        catch (...)
        {
            commit_blew = true;
        }
        cg::test::check(
            r,
            !commit_blew && sum.failed == 0,
            std::format(
                "commit survives the reachability sweep (exception {}, "
                "failed TUs {})",
                commit_blew,
                sum.failed));
        if (commit_blew || sum.failed != 0)
        {
            return;
        }

        bool umbrella_row = false;
        bool header_row = false;
        for (const db::FileRow& fr : db::all_files(store))
        {
            umbrella_row = umbrella_row || fr.path.ends_with("/umbrella.hxx");
            header_row = header_row || fr.path.ends_with("/pch.h");
        }
        cg::test::check(
            r,
            umbrella_row && header_row,
            std::format(
                "PCH declaration-domain file rows survive the sweep "
                "(umbrella {}, header {})",
                umbrella_row,
                header_row));
        bool marker_symbol = false;
        bool answer_symbol = false;
        for (const db::FullSymbolRow& s : db::all_symbol_rows(store))
        {
            marker_symbol = marker_symbol || s.name == "PchCommitMarker";
            answer_symbol = answer_symbol || s.name == "pch_commit_answer";
        }
        cg::test::check(
            r,
            marker_symbol && answer_symbol,
            std::format(
                "umbrella-closure symbols are in the db (marker {}, "
                "answer {})",
                marker_symbol,
                answer_symbol));
    }

    const cg::test::Registrar reg_declared_pch_commit{
        "incr.declared_pch.cmake_corpus_commit_survives_reachability_sweep",
        &declared_pch_cmake_corpus_commit};

    /**
     * @brief 写入混合头文件语料（mix.h + a.c + b.cpp），按顺序生成编译数据库。
     *
     * @param tree      语料根目录。
     * @param cpp_first 为真时 compile_commands.json 把 b.cpp 排在 a.c 之前。
     */
    void write_mixed_c_cxx_corpus(const fs::path& tree, bool cpp_first)
    {
        fs::create_directories(tree);
        write_file(
            tree / "mix.h",
            "#ifndef __cplusplus\n"
            "#include <stdbool.h>\n"
            "#endif\n"
            "#include <stddef.h>\n"
            "static inline int mix_bool(bool flag) { return flag ? 1 : 0; }\n"
            "static inline int mix_wchar(wchar_t ch) { return (int)ch; }\n"
            "static inline void mix_noproto(void (*cb)()) { (void)cb; }\n");
        write_file(
            tree / "a.c",
            "#include \"mix.h\"\n"
            "int use_c(void) { return mix_bool(true); }\n");
        write_file(
            tree / "b.cpp",
            "#include \"mix.h\"\n"
            "int use_cpp() { return mix_bool(true); }\n");
        constexpr std::string_view c_entry =
            "  {\"directory\": \".\", \"file\": \"a.c\", \"command\": "
            "\"cc -I . -std=c11 -c a.c -o a.o\"}";
        constexpr std::string_view cpp_entry =
            "  {\"directory\": \".\", \"file\": \"b.cpp\", \"command\": "
            "\"c++ -std=c++23 -I . -c b.cpp -o b.o\"}";
        write_file(
            tree / "compile_commands.json",
            cpp_first ? std::format("[\n{},\n{}\n]\n", cpp_entry, c_entry)
                      : std::format("[\n{},\n{}\n]\n", c_entry, cpp_entry));
    }

    /**
     * @brief 校验库内混合头文件关键符号形态：mix_bool 占唯一一行且显示拼写
     *        固定为 C++ 的 ["bool"]；mix_wchar 与 mix_noproto 仍各占两行。
     */
    void check_mixed_header_symbols(
        R&               r,
        const fs::path&  db_file,
        std::string_view label)
    {
        db::GraphStore                 store{db_file.string()};
        std::vector<db::FullSymbolRow> bool_rows;
        std::size_t                    wchar_count = 0;
        std::size_t                    noproto_count = 0;
        for (const db::FullSymbolRow& s : db::all_symbol_rows(store))
        {
            if (s.name == "mix_bool")
            {
                bool_rows.push_back(s);
            }
            else if (s.name == "mix_wchar")
            {
                ++wchar_count;
            }
            else if (s.name == "mix_noproto")
            {
                ++noproto_count;
            }
        }
        cg::test::check(
            r,
            bool_rows.size() == 1,
            std::format("[{}] mix_bool merges into a single row", label));
        if (bool_rows.size() == 1)
        {
            cg::test::check(
                r,
                bool_rows[0].param_types == "[\"bool\"]",
                std::format(
                    "[{}] mix_bool keeps C++ spelling [\"bool\"]",
                    label));
        }
        cg::test::check(
            r,
            wchar_count == 2,
            std::format("[{}] mix_wchar stays split across C and C++", label));
        cg::test::check(
            r,
            noproto_count == 2,
            std::format(
                "[{}] mix_noproto stays split across C and C++",
                label));
    }

    /**
     * @brief 混合头文件五表顺序无关等价：C 在前与 C++ 在前两种编译数据库顺序
     *        （分别覆盖关波与开波）产出的 symbols/edges/includes/imports/files
     *        五张表逐行完全相同。
     */
    void equiv_mixed_c_cxx_header_order(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "mixed-c-cxx-order"};
        const fs::path& base = scratch.base;

        for (const bool wave : {false, true})
        {
            const cg::test::EnvScope wave_env{"CCG_WAVE_SIZE"};
            wave_env.set(wave ? "1" : "0");
            const std::string tag = wave ? "mixed-order-wave" : "mixed-order";
            const fs::path    tree_c = base / (tag + "-c-first");
            const fs::path    tree_cpp = base / (tag + "-cpp-first");
            const fs::path    db_c = base / (tag + "-c-first.db");
            const fs::path    db_cpp = base / (tag + "-cpp-first.db");
            write_mixed_c_cxx_corpus(tree_c, /*cpp_first=*/false);
            write_mixed_c_cxx_corpus(tree_cpp, /*cpp_first=*/true);

            const cg::graph::IndexSummary sum_c =
                index_tree(tree_c, db_c, {.force = true});
            const cg::graph::IndexSummary sum_cpp =
                index_tree(tree_cpp, db_cpp, {.force = true});
            cg::test::check(
                r,
                sum_c.failed == 0 && sum_cpp.failed == 0,
                std::format("[{}] both compile database orders succeed", tag));
            check_mixed_header_symbols(r, db_c, tag + "/c-first");
            check_mixed_header_symbols(r, db_cpp, tag + "/cpp-first");
            check_no_zero_vote_rows(r, db_c);
            check_no_zero_vote_rows(r, db_cpp);
            expect_equal(
                r,
                db_c,
                db_cpp,
                tag,
                cg::util::norm_path(tree_c.generic_string()),
                cg::util::norm_path(tree_cpp.generic_string()));
        }
    }

    /**
     * @brief 混合头文件仅改 C 文件增量等价：全量建库后只编辑 a.c 并跑增量，
     *        mix_bool 保持唯一一行且保留 C++ 显示拼写 ["bool"]，五张表与干净
     *        全量参照库逐行完全等价。
     */
    void equiv_mixed_c_cxx_incremental_c_only_edit(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "mixed-c-cxx-incr"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        write_mixed_c_cxx_corpus(tree, /*cpp_first=*/false);

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "mixed-c-cxx-incr baseline indexes full and clean");
        check_mixed_header_symbols(r, db_inc, "mixed-c-cxx-incr/baseline");

        write_file(
            tree / "a.c",
            "#include \"mix.h\"\n"
            "int use_c(void) { return mix_bool(true); }\n"
            "int use_c_extra(void) { return mix_bool(false); }\n");
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.failed == 0 && second.mode == "incremental"
                && second.stale == 1 && second.fresh == 0
                && second.skipped == 1,
            std::format(
                "mixed-c-cxx-incr C-only edit reparses only the C TU "
                "incrementally (mode {}, failed {}, stale {}, fresh {}, "
                "skipped {})",
                second.mode,
                second.failed,
                second.stale,
                second.fresh,
                second.skipped));
        check_mixed_header_symbols(r, db_inc, "mixed-c-cxx-incr/after-c-edit");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_reference(r, base, tree, db_inc, "mixed-c-cxx-incr");
    }

    /**
     * @brief 模板实例证据的增量定点同步等价：在模板头未变（不在重写集内）的
     *        前提下，源文件新增模板调用、删除模板调用以及条目移出编译数据库，
     *        增量库与全量参照逐行相同，且不误伤同一行上其它非依赖调用边。
     */
    void equiv_template_inst_add_remove_retire(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "tpl-inst-sync"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "tmpl.h",
            "#pragma once\n"
            "int pick(int x);\n"
            "int pick(double x);\n"
            "int plain_helper();\n"
            "template <class T>\n"
            "int wrap(T v) { return plain_helper() + pick(v); }\n");
        write_file(
            tree / "defs.cpp",
            "#include \"tmpl.h\"\n"
            "int pick(int x) { return x + 1; }\n"
            "int pick(double x) { return static_cast<int>(x); }\n"
            "int plain_helper() { return 7; }\n");
        write_file(
            tree / "a.cpp",
            "#include \"tmpl.h\"\n"
            "int use_a() { return wrap(1); }\n");
        write_file(
            tree / "b.cpp",
            "#include \"tmpl.h\"\n"
            "int use_b() { return 0; }\n");
        write_cdb_listing(tree, {"defs.cpp", "a.cpp", "b.cpp"});

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "tpl-inst-sync baseline indexes full and clean");

        // 增量新增一次模板调用（tmpl.h 未变、不在重写集内）。
        write_file(
            tree / "b.cpp",
            "#include \"tmpl.h\"\n"
            "int use_b() { return wrap(2.5); }\n");
        const cg::graph::IndexSummary added = index_tree(tree, db_inc);
        cg::test::check(
            r,
            added.mode == "incremental" && added.failed == 0
                && added.stale == 1,
            "tpl-inst-sync add-call run reparses only b.cpp");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "tpl-inst-sync-add");

        // 增量删除该模板调用（tmpl.h 仍未变；同行 plain_helper 边必须保留）。
        write_file(
            tree / "b.cpp",
            "#include \"tmpl.h\"\n"
            "int use_b() { return 1; }\n");
        const cg::graph::IndexSummary removed = index_tree(tree, db_inc);
        cg::test::check(
            r,
            removed.mode == "incremental" && removed.failed == 0
                && removed.stale == 1,
            "tpl-inst-sync remove-call run reparses only b.cpp");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "tpl-inst-sync-remove");

        // 移除编译数据库中的 a.cpp 条目（条目退役 + 清除）：wrap -> pick(int)
        // 同步消失，plain_helper 边保留，与全量参照逐行一致。
        write_cdb_listing(tree, {"defs.cpp", "b.cpp"});
        const cg::graph::IndexSummary retired = index_tree(tree, db_inc);
        cg::test::check(
            r,
            retired.mode == "incremental" && retired.failed == 0,
            "tpl-inst-sync retire-entry run succeeds cleanly");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "tpl-inst-sync-retire");
    }

    /**
     * @brief 未解析调用表与模板实例证据的增量双向同步等价：模板头未变（不
     *        在重写集内）时，站点从无实例变有实例须删除对应未解析调用行并建
     *        精确边，再从有实例变无实例须删旧边并补回原未解析调用行，每一步
     *        均与干净全量参照逐行一致。
     */
    void equiv_unresolved_calls_evidence_transitions(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "unres-evidence-trans"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "tmpl.h",
            "#pragma once\n"
            "int pick(int x);\n"
            "template <class T>\n"
            "int wrap(T v) { return pick(v); }\n");
        write_file(
            tree / "defs.cpp",
            "#include \"tmpl.h\"\n"
            "int pick(int x) { return x + 1; }\n");
        write_file(
            tree / "a.cpp",
            "#include \"tmpl.h\"\n"
            "int use_a() { return 0; }\n");
        write_cdb_listing(tree, {"defs.cpp", "a.cpp"});

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0 && first.unresolved == 0
                && first.unresolved_calls == 1,
            "unres-trans baseline records pick(v) in unresolved_calls");
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "unres-trans-none");

        // 无实例 -> 有实例（tmpl.h 不改，只改 a.cpp）。
        write_file(
            tree / "a.cpp",
            "#include \"tmpl.h\"\n"
            "int use_a() { return wrap(1); }\n");
        const cg::graph::IndexSummary gained = index_tree(tree, db_inc);
        cg::test::check(
            r,
            gained.mode == "incremental" && gained.failed == 0
                && gained.stale == 1,
            "unres-trans gain-evidence reparses only a.cpp");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                store.count_unresolved_calls() == 0,
                "unres-trans gain-evidence removes unresolved_calls row");
        }
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "unres-trans-gained");

        // 有实例 -> 无实例（tmpl.h 仍不改，只改 a.cpp）。
        write_file(
            tree / "a.cpp",
            "#include \"tmpl.h\"\n"
            "int use_a() { return 2; }\n");
        const cg::graph::IndexSummary lost = index_tree(tree, db_inc);
        cg::test::check(
            r,
            lost.mode == "incremental" && lost.failed == 0 && lost.stale == 1,
            "unres-trans lose-evidence reparses only a.cpp");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                store.count_unresolved_calls() == 1,
                "unres-trans lose-evidence restores unresolved_calls row");
        }
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "unres-trans-lost");
    }

    /**
     * @brief 被调目标定义在同一源文件且与模板调用一同删掉（或条目移出构建）
     *        而模板头未动时，删除死符号触发外键级联清空模板证据后，增量仍须
     *        为存活模板站点补回未解析调用行并与全量参照逐行一致。
     */
    void equiv_unresolved_calls_dead_target_cascade(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "unres-dead-target-cascade"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "tmpl.h",
            "#pragma once\n"
            "template <class T>\n"
            "int wrap(T v) { return v.go(); }\n");
        const std::string a_with_helper = "#include \"tmpl.h\"\n"
                                          "struct Helper {\n"
                                          "    int go() { return 7; }\n"
                                          "};\n"
                                          "int use_a() {\n"
                                          "    Helper h;\n"
                                          "    return wrap(h);\n"
                                          "}\n";
        write_file(tree / "a.cpp", a_with_helper);
        write_file(
            tree / "b.cpp",
            "#include \"tmpl.h\"\n"
            "int use_b() { return 0; }\n");
        write_cdb_listing(tree, {"a.cpp", "b.cpp"});

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0 && first.unresolved == 0
                && first.unresolved_calls == 0,
            "dead-target-cascade baseline links wrap to Helper::go");
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "dead-cascade-base");

        // 同文件删掉 Helper 定义与 wrap(h) 调用，tmpl.h 未动：Helper::go 进确死
        // 集合被提前删除并级联清掉证据行，增量须补回 v.go 的未解析调用记录。
        write_file(
            tree / "a.cpp",
            "#include \"tmpl.h\"\n"
            "int use_a() { return 1; }\n");
        const cg::graph::IndexSummary edited = index_tree(tree, db_inc);
        cg::test::check(
            r,
            edited.mode == "incremental" && edited.failed == 0
                && edited.stale == 1,
            "dead-target-cascade edit reparses only a.cpp");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                store.count_unresolved_calls() == 1,
                "dead-target-cascade edit restores unresolved_calls row");
        }
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "dead-cascade-edited");

        // 恢复 a.cpp 后再把 a.cpp 移出编译数据库，覆盖归零删行级联补回路径。
        write_file(tree / "a.cpp", a_with_helper);
        const cg::graph::IndexSummary restored = index_tree(tree, db_inc);
        cg::test::check(
            r,
            restored.mode == "incremental" && restored.failed == 0,
            "dead-target-cascade restore succeeds");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                store.count_unresolved_calls() == 0,
                "dead-target-cascade restore removes unresolved_calls row");
        }
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "dead-cascade-restored");

        write_cdb_listing(tree, {"b.cpp"});
        const cg::graph::IndexSummary retired = index_tree(tree, db_inc);
        cg::test::check(
            r,
            retired.mode == "incremental" && retired.failed == 0,
            "dead-target-cascade retire a.cpp succeeds");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                store.count_unresolved_calls() == 1,
                "dead-target-cascade retire restores unresolved_calls row");
        }
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "dead-cascade-retired");
    }

    /**
     * @brief 模板虚调用证据持久化与增量等价：无实例 <-> 有虚实例，以及虚实例与
     *        非虚实例共存时单删非虚实例，模板头未动时未解析调用表与静态边均须
     *        与全量参照逐行一致。
     */
    void equiv_unresolved_calls_virtual_evidence_transitions(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "unres-virt-evidence"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "tmpl.h",
            "#pragma once\n"
            "template <class T>\n"
            "int call_area(T& s) { return s.area(); }\n");
        write_file(
            tree / "shape.h",
            "#pragma once\n"
            "struct Shape {\n"
            "    virtual int area() = 0;\n"
            "    virtual ~Shape() = default;\n"
            "};\n"
            "struct Rect : Shape {\n"
            "    int area() override { return 4; }\n"
            "};\n"
            "struct Plain {\n"
            "    int area() { return 2; }\n"
            "};\n");
        write_file(
            tree / "a.cpp",
            "#include \"tmpl.h\"\n"
            "#include \"shape.h\"\n"
            "int use_a() { return 0; }\n");
        write_file(
            tree / "b.cpp",
            "#include \"tmpl.h\"\n"
            "#include \"shape.h\"\n"
            "int use_b() { return 0; }\n");
        write_cdb_listing(tree, {"a.cpp", "b.cpp"});

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0 && first.unresolved == 0
                && first.unresolved_calls == 1,
            "virt-ev baseline records s.area in unresolved_calls");
        compare_full_analysis_reference(r, base, tree, db_inc, "virt-ev-none");

        // 无实例 -> 有虚实例（tmpl.h 未动）：压制 unresolved_calls
        // 且不发静态边。
        write_file(
            tree / "a.cpp",
            "#include \"tmpl.h\"\n"
            "#include \"shape.h\"\n"
            "int use_a() { Rect rect; Shape& ref = rect; return call_area(ref); }\n");
        const cg::graph::IndexSummary gained_virt = index_tree(tree, db_inc);
        cg::test::check(
            r,
            gained_virt.mode == "incremental" && gained_virt.failed == 0
                && gained_virt.stale == 1,
            "virt-ev add virtual instance reparses only a.cpp");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                store.count_unresolved_calls() == 0,
                "virt-ev add virtual instance removes unresolved_calls row");
        }
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "virt-ev-only-virt");

        // 共存：b.cpp 增加非虚实例，再删掉 b.cpp 非虚实例（a.cpp 虚实例仍在）。
        write_file(
            tree / "b.cpp",
            "#include \"tmpl.h\"\n"
            "#include \"shape.h\"\n"
            "int use_b() { Plain p; return call_area(p); }\n");
        const cg::graph::IndexSummary both = index_tree(tree, db_inc);
        cg::test::check(
            r,
            both.mode == "incremental" && both.failed == 0 && both.stale == 1,
            "virt-ev add non-virtual instance reparses only b.cpp");
        compare_full_analysis_reference(r, base, tree, db_inc, "virt-ev-both");

        write_file(
            tree / "b.cpp",
            "#include \"tmpl.h\"\n"
            "#include \"shape.h\"\n"
            "int use_b() { return 1; }\n");
        const cg::graph::IndexSummary drop_nonvirt = index_tree(tree, db_inc);
        cg::test::check(
            r,
            drop_nonvirt.mode == "incremental" && drop_nonvirt.failed == 0
                && drop_nonvirt.stale == 1,
            "virt-ev drop non-virtual instance reparses only b.cpp");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                store.count_unresolved_calls() == 0,
                "virt-ev remaining virtual instance keeps unresolved_calls empty");
        }
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "virt-ev-after-drop-nv");

        // 有虚实例 -> 无实例（tmpl.h 仍未动）：补回 unresolved_calls。
        write_file(
            tree / "a.cpp",
            "#include \"tmpl.h\"\n"
            "#include \"shape.h\"\n"
            "int use_a() { return 2; }\n");
        const cg::graph::IndexSummary lost_virt = index_tree(tree, db_inc);
        cg::test::check(
            r,
            lost_virt.mode == "incremental" && lost_virt.failed == 0
                && lost_virt.stale == 1,
            "virt-ev drop virtual instance reparses only a.cpp");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                store.count_unresolved_calls() == 1,
                "virt-ev drop virtual instance restores unresolved_calls row");
        }
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "virt-ev-lost-all");
    }

    /**
     * @brief 被调目标定义在独立源文件 target.cpp（声明在 target.h），另一未改
     *        动的 caller.cpp 实例化模板调用它；当增量仅把 target.cpp 移出编译
     *        数据库时，target.cpp 由不可达清扫整文件抹除并经外键级联清空
     *        caller.cpp 贡献的模板证据，增量仍须为存活模板站点补回未解析调用
     *        行并与全量参照逐行一致。
     */
    void equiv_unresolved_calls_retired_target_file_cascade(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "unres-retired-target-file"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "target.h",
            "#pragma once\n"
            "int target(int x);\n");
        write_file(
            tree / "tmpl.h",
            "#pragma once\n"
            "#include \"target.h\"\n"
            "template <class T>\n"
            "int wrap(T v) { return target(v); }\n");
        write_file(
            tree / "target.cpp",
            "#include \"target.h\"\n"
            "int target(int x) { return x + 1; }\n");
        write_file(
            tree / "caller.cpp",
            "#include \"tmpl.h\"\n"
            "int use_caller() { return wrap(1); }\n");
        write_cdb_listing(tree, {"target.cpp", "caller.cpp"});

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0 && first.unresolved == 0
                && first.unresolved_calls == 0,
            "retired-target-file baseline links wrap to target(int)");
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "retired-target-base");

        // 仅把 target.cpp 移出编译数据库，caller.cpp 与 tmpl.h 纹丝未动。
        write_cdb_listing(tree, {"caller.cpp"});
        const cg::graph::IndexSummary retired = index_tree(tree, db_inc);
        cg::test::check(
            r,
            retired.mode == "incremental" && retired.failed == 0
                && retired.stale == 0 && retired.purged_files == 1,
            std::format(
                "retired-target-file purges target.cpp without reparsing "
                "caller.cpp (mode {}, failed {}, stale {}, purged {})",
                retired.mode,
                retired.failed,
                retired.stale,
                retired.purged_files));
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                store.count_unresolved_calls() == 1,
                "retired-target-file cascade restores unresolved_calls row");
        }
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "retired-target-after");
    }

    /**
     * @brief 同一模板虚调用点由两个虚实例缩减为一个虚实例（两类均存活、模板
     *        头文件未动）：增量更新必须把 call_sites.receiver_static 缩回仅剩
     *        存活实例的宿主类，恢复 1.0 精确派发边，并与全量参照逐行等价。
     */
    void equiv_template_virtual_instance_shrink(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "tpl-virt-shrink"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "shapes.hpp",
            "#pragma once\n"
            "struct Shape {\n"
            "    virtual int area() = 0;\n"
            "    virtual ~Shape() = default;\n"
            "};\n"
            "struct Circle : Shape {\n"
            "    int area() override { return 1; }\n"
            "};\n"
            "struct Square : Shape {\n"
            "    int area() override { return 2; }\n"
            "};\n"
            "template <class T> T* opaque_ptr();\n"
            "template <class T>\n"
            "int measure() { return opaque_ptr<T>()->area(); }\n");
        write_file(
            tree / "a.cpp",
            "#include \"shapes.hpp\"\n"
            "int run_a() { Circle c; return measure<Circle>() + c.area(); }\n");
        write_file(
            tree / "b.cpp",
            "#include \"shapes.hpp\"\n"
            "int keep_sq() { Square s; return s.area(); }\n"
            "int run_b() { return measure<Square>(); }\n");
        write_cdb_listing(tree, {"a.cpp", "b.cpp"});

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0 && first.unresolved == 0,
            "virt-shrink baseline indexes cleanly");
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "virt-shrink-both");

        // 仅改 b.cpp 删去 measure<Square>()，保留 Square 存活，不动
        // shapes.hpp。
        write_file(
            tree / "b.cpp",
            "#include \"shapes.hpp\"\n"
            "int keep_sq() { Square s; return s.area(); }\n"
            "int run_b() { return 0; }\n");
        const cg::graph::IndexSummary shrunk = index_tree(tree, db_inc);
        cg::test::check(
            r,
            shrunk.mode == "incremental" && shrunk.failed == 0
                && shrunk.stale == 1,
            "virt-shrink reparses only b.cpp");
        {
            db::GraphStore store{db_inc.string()};
            const auto measure = db::find_symbols(store, "measure", {}, false);
            cg::test::check(
                r,
                measure.matches.size() == 1,
                "virt-shrink finds unique measure template");
            if (measure.matches.size() == 1)
            {
                const db::SymId mid = measure.matches.front().id;
                bool            found_site = false;
                for (const db::CallSiteRow& cs : store.all_call_sites())
                {
                    if (cs.caller_id == mid && cs.is_virtual)
                    {
                        found_site = true;
                        cg::test::check(
                            r,
                            cs.receiver_static.find("Circle")
                                    != std::string::npos
                                && cs.receiver_static.find("Square")
                                       == std::string::npos,
                            std::format(
                                "virt-shrink prunes Square from "
                                "receiver_static (got '{}')",
                                cs.receiver_static));
                    }
                }
                cg::test::check(
                    r,
                    found_site,
                    "virt-shrink retains measure virtual call site");
                const std::vector<db::EdgeRow> vds = store.edges_of_raw(
                    mid,
                    /*outgoing=*/true,
                    db::EdgeType::VirtualDispatch);
                cg::test::check(
                    r,
                    vds.size() == 1 && vds.front().confidence == 1.0,
                    std::format(
                        "virt-shrink restores 1.0 dispatch edge (count={}, "
                        "conf={})",
                        vds.size(),
                        vds.empty() ? -1.0 : vds.front().confidence));
            }
        }
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "virt-shrink-one");
    }

    /**
     * @brief 同一行同时存在普通非依赖调用和模板依赖调用且指向同一目标时：
     *        1. 单实例查询另一类型不得把同行普通调用边误过滤掉；
     *        2. 非重写文件增量删去该模板实例后，不得误删普通调用边，且增量库
     *           （含 attrs 与 occurrences）与全量参照逐行等价；
     *        3. 随后增量恢复该模板实例仍与全量参照逐行等价。
     */
    void equiv_template_sameline_direct_and_dependent_call(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "tpl-sameline-direct"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "tpl.hpp",
            "#pragma once\n"
            "int pick(int x) { return x + 1; }\n"
            "int pick(double x) { return static_cast<int>(x) + 2; }\n"
            "template <class T>\n"
            "int run(T v) { return pick(1) + pick(v); }\n");
        write_file(
            tree / "a.cpp",
            "#include \"tpl.hpp\"\n"
            "int use_a() { return run(2); }\n");
        write_file(
            tree / "b.cpp",
            "#include \"tpl.hpp\"\n"
            "int use_b() { return run(3.5); }\n");
        write_cdb_listing(tree, {"a.cpp", "b.cpp"});

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0 && first.unresolved == 0,
            "sameline baseline indexes cleanly");
        compare_full_analysis_reference(r, base, tree, db_inc, "sameline-both");

        // 单实例查询 run<double>：同行普通调用 pick(1) 必须放行，不能被误过滤。
        {
            db::GraphStore store{db_inc.string()};
            const auto     run_f = db::find_symbols(store, "run", {}, false);
            cg::test::check(
                r,
                run_f.matches.size() == 1,
                "sameline finds unique run template");
            if (run_f.matches.size() == 1)
            {
                const db::SymId run_id = run_f.matches.front().id;
                std::string     double_usr;
                for (const db::TemplateSeenInstRow& inst :
                     store.template_seen_instances_of(run_id))
                {
                    if (inst.inst_display.find("double") != std::string::npos)
                    {
                        double_usr = inst.inst_usr;
                    }
                }
                cg::test::check(
                    r,
                    !double_usr.empty(),
                    "sameline records run<double> seen instance");
                if (!double_usr.empty())
                {
                    const cg::graph::NeighborsResult res = cg::graph::callees(
                        store,
                        run_id,
                        1,
                        true,
                        cg::graph::DispatchMode::Precise,
                        double_usr);
                    bool has_int = false;
                    bool has_double = false;
                    for (const cg::graph::NeighborEntry& e : res.entries)
                    {
                        const auto sym = db::get_symbol(store, e.id);
                        if (!sym.has_value() || sym->name != "pick"
                            || !sym->param_types.has_value())
                        {
                            continue;
                        }
                        if (sym->param_types->find("int") != std::string::npos)
                        {
                            has_int = true;
                        }
                        if (sym->param_types->find("double")
                            != std::string::npos)
                        {
                            has_double = true;
                        }
                    }
                    cg::test::check(
                        r,
                        has_int && has_double,
                        "sameline run<double> keeps direct pick(int) and "
                        "dependent pick(double)");
                }
            }
        }

        // 只改 a.cpp 删去 run(2)，不动 tpl.hpp：同行普通调用 pick(1) 不得误删。
        write_file(
            tree / "a.cpp",
            "#include \"tpl.hpp\"\n"
            "int use_a() { return 0; }\n");
        const cg::graph::IndexSummary dropped = index_tree(tree, db_inc);
        cg::test::check(
            r,
            dropped.mode == "incremental" && dropped.failed == 0
                && dropped.stale == 1,
            "sameline drop run(2) reparses only a.cpp");
        {
            db::GraphStore store{db_inc.string()};
            const auto     run_f = db::find_symbols(store, "run", {}, false);
            cg::test::check(
                r,
                run_f.matches.size() == 1,
                "sameline run remains unique after drop");
            if (run_f.matches.size() == 1)
            {
                const std::vector<db::EdgeRow> calls = store.edges_of_raw(
                    run_f.matches.front().id,
                    /*outgoing=*/true,
                    db::EdgeType::Calls);
                bool kept_int = false;
                for (const db::EdgeRow& e : calls)
                {
                    const auto sym = db::get_symbol(store, e.dst);
                    if (sym.has_value() && sym->name == "pick"
                        && sym->param_types.has_value()
                        && sym->param_types->find("int") != std::string::npos)
                    {
                        kept_int =
                            (e.attrs & db::edge_attrs::call_source_direct) != 0
                            && (e.attrs
                                & db::edge_attrs::call_source_template_evidence)
                                   == 0;
                    }
                }
                cg::test::check(
                    r,
                    kept_int,
                    "sameline drop run(2) keeps direct pick(int) edge and "
                    "clears template-evidence bit");
            }
        }
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "sameline-dropped");

        // 再改 a.cpp 恢复 run(2)，不动 tpl.hpp：补回模板证据位且不翻倍次数。
        write_file(
            tree / "a.cpp",
            "#include \"tpl.hpp\"\n"
            "int use_a() { return run(2); }\n");
        const cg::graph::IndexSummary restored = index_tree(tree, db_inc);
        cg::test::check(
            r,
            restored.mode == "incremental" && restored.failed == 0
                && restored.stale == 1,
            "sameline restore run(2) reparses only a.cpp");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "sameline-restored");
    }

    const cg::test::Registrar reg_mixed_c_cxx_header_order{
        "incr.equiv.mixed_c_cxx_header_order",
        &equiv_mixed_c_cxx_header_order};
    const cg::test::Registrar reg_mixed_c_cxx_incremental_c_only_edit{
        "incr.equiv.mixed_c_cxx_incremental_c_only_edit",
        &equiv_mixed_c_cxx_incremental_c_only_edit};
    const cg::test::Registrar reg_template_inst_add_remove_retire{
        "incr.equiv.template_inst_add_remove_retire",
        &equiv_template_inst_add_remove_retire};
    const cg::test::Registrar reg_unresolved_calls_evidence_transitions{
        "incr.equiv.unresolved_calls_evidence_transitions",
        &equiv_unresolved_calls_evidence_transitions};
    const cg::test::Registrar reg_unresolved_calls_dead_target_cascade{
        "incr.equiv.unresolved_calls_dead_target_cascade",
        &equiv_unresolved_calls_dead_target_cascade};
    const cg::test::Registrar reg_unresolved_calls_virtual_evidence_transitions{
        "incr.equiv.unresolved_calls_virtual_evidence_transitions",
        &equiv_unresolved_calls_virtual_evidence_transitions};
    const cg::test::Registrar reg_unresolved_calls_retired_target_file_cascade{
        "incr.equiv.unresolved_calls_retired_target_file_cascade",
        &equiv_unresolved_calls_retired_target_file_cascade};
    const cg::test::Registrar reg_template_virtual_instance_shrink{
        "incr.equiv.template_virtual_instance_shrink",
        &equiv_template_virtual_instance_shrink};
    /** @brief 取指定调用者的全部虚调用点行（调用者须唯一；没有返回空）。 */
    [[nodiscard]]
    auto virtual_sites_of(const fs::path& db_file, std::string_view caller)
        -> std::vector<db::CallSiteRow>
    {
        db::GraphStore       store{db_file.string()};
        const db::FindResult found =
            db::find_symbols(store, caller, db::SymbolFilter{}, false);
        if (found.matches.size() != 1)
        {
            return {};
        }
        std::vector<db::CallSiteRow> out;
        for (const db::CallSiteRow& cs : db::all_call_sites(store))
        {
            if (cs.caller_id == found.matches.front().id && cs.is_virtual)
            {
                out.push_back(cs);
            }
        }
        return out;
    }

    /** @brief 检查虚调用点集合中是否存在指定宿主类的行且静态接收者匹配。 */
    [[nodiscard]]
    auto has_virtual_site_for_parent(
        std::span<const db::CallSiteRow> sites,
        std::string_view                 parent,
        std::string_view                 static_needle) -> bool
    {
        for (const db::CallSiteRow& cs : sites)
        {
            if (cs.callee_parent == parent && !cs.callee_key.empty()
                && cs.receiver_static.find(static_needle) != std::string::npos)
            {
                return true;
            }
        }
        return false;
    }

    /** @brief 往模板虚调用点用例的树里写公共头文件（形状类与量测模板）。 */
    void write_virt_site_tree(const fs::path& tree)
    {
        write_file(
            tree / "shapes.hpp",
            "#pragma once\n"
            "struct Shape {\n"
            "    virtual int area() const = 0;\n"
            "    virtual ~Shape() = default;\n"
            "};\n"
            "struct Circle : Shape {\n"
            "    int area() const override { return 1; }\n"
            "};\n"
            "struct Square : Shape {\n"
            "    int area() const override { return 2; }\n"
            "};\n");
        write_file(
            tree / "measure.hpp",
            "#pragma once\n"
            "template <class T>\n"
            "int measure(const T& s) {\n"
            "    return s.area();\n"
            "}\n");
    }

    /**
     * @brief 模板里多个实例的虚调用按目标虚方法各自独立落成调用点行，与编译
     *        数据库的条目顺序无关：正序与逆序两个全量库逐行相同（含分析面），
     *        Circle::area 与 Square::area 各自独立成行。
     */
    void equiv_template_virtual_site_callee_order_independent(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "tpl-virt-order"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_virt_site_tree(tree);
        write_file(
            tree / "a.cpp",
            "#include \"measure.hpp\"\n"
            "#include \"shapes.hpp\"\n"
            "int run_a() { Circle c; return measure(c); }\n");
        write_file(
            tree / "b.cpp",
            "#include \"measure.hpp\"\n"
            "#include \"shapes.hpp\"\n"
            "int run_b() { Square s; return measure(s); }\n");

        write_cdb_listing(tree, {"a.cpp", "b.cpp"});
        const fs::path db_fwd = base / "fwd.db";
        const auto     fwd = index_tree(tree, db_fwd);
        write_cdb_listing(tree, {"b.cpp", "a.cpp"});
        const fs::path db_rev = base / "rev.db";
        const auto     rev = index_tree(tree, db_rev);
        cg::test::check(
            r,
            fwd.mode == "full" && fwd.failed == 0 && rev.mode == "full"
                && rev.failed == 0,
            "virt-order both compile database orders index full and clean");

        const std::string strip = cg::util::norm_path(tree.generic_string());
        expect_equal(r, db_fwd, db_rev, "virt-order", strip, strip);
        expect_analysis_equal(r, db_fwd, db_rev, "virt-order", strip, strip);
        for (const fs::path& db : {db_fwd, db_rev})
        {
            const std::vector<db::CallSiteRow> sites =
                virtual_sites_of(db, "measure");
            cg::test::check(
                r,
                sites.size() == 2
                    && has_virtual_site_for_parent(sites, "Circle", "Circle")
                    && has_virtual_site_for_parent(sites, "Square", "Square"),
                std::format(
                    "virt-order splits Circle::area and Square::area into two "
                    "distinct rows (count={})",
                    sites.size()));
        }
    }

    /**
     * @brief 模板虚调用点按目标虚方法拆行后的增量同步：起步只有 Square 实例；
     *        模板头不动、a.cpp 后加 Circle 实例时新增 Circle::area 行；再拿掉
     *        先入库的 Square 实例时精准删去 Square::area 行。每一步都与全量参照
     *        逐行相同（含分析面）。
     */
    void equiv_template_virtual_site_callee_add_drop(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "tpl-virt-callee"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_virt_site_tree(tree);
        const std::string a_without =
            "#include \"measure.hpp\"\n"
            "#include \"shapes.hpp\"\n"
            "int run_a() { Circle c; return c.area(); }\n";
        const std::string a_with =
            "#include \"measure.hpp\"\n"
            "#include \"shapes.hpp\"\n"
            "int run_a() { Circle c; return measure(c) + c.area(); }\n";
        const std::string b_with =
            "#include \"measure.hpp\"\n"
            "#include \"shapes.hpp\"\n"
            "int run_b() { Square s; return measure(s); }\n";
        const std::string b_without =
            "#include \"measure.hpp\"\n"
            "#include \"shapes.hpp\"\n"
            "int run_b() { Square s; return s.area(); }\n";
        write_file(tree / "a.cpp", a_without);
        write_file(tree / "b.cpp", b_with);
        write_cdb_listing(tree, {"a.cpp", "b.cpp"});

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "virt-callee baseline indexes cleanly");
        {
            const std::vector<db::CallSiteRow> sites =
                virtual_sites_of(db_inc, "measure");
            cg::test::check(
                r,
                sites.size() == 1
                    && has_virtual_site_for_parent(sites, "Square", "Square"),
                "virt-callee baseline has only Square::area row");
        }
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "virt-callee-baseline");

        // 后加一个虚实例：measure.hpp 未动、不在重写集里。
        write_file(tree / "a.cpp", a_with);
        const cg::graph::IndexSummary added = index_tree(tree, db_inc);
        cg::test::check(
            r,
            added.mode == "incremental" && added.failed == 0
                && added.stale == 1,
            "virt-callee add virtual instance reparses only a.cpp");
        {
            const std::vector<db::CallSiteRow> sites =
                virtual_sites_of(db_inc, "measure");
            cg::test::check(
                r,
                sites.size() == 2
                    && has_virtual_site_for_parent(sites, "Circle", "Circle")
                    && has_virtual_site_for_parent(sites, "Square", "Square"),
                "virt-callee add creates Circle::area row alongside "
                "Square::area");
        }
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "virt-callee-added");

        // 拿掉先入库的那个虚实例：精准删掉 Square::area 行。
        write_file(tree / "b.cpp", b_without);
        const cg::graph::IndexSummary dropped = index_tree(tree, db_inc);
        cg::test::check(
            r,
            dropped.mode == "incremental" && dropped.failed == 0
                && dropped.stale == 1,
            "virt-callee drop first-stored instance reparses only b.cpp");
        {
            const std::vector<db::CallSiteRow> sites =
                virtual_sites_of(db_inc, "measure");
            cg::test::check(
                r,
                sites.size() == 1
                    && has_virtual_site_for_parent(sites, "Circle", "Circle"),
                "virt-callee drop removes Square::area row and retains "
                "Circle::area");
        }
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "virt-callee-dropped-first");
    }

    /**
     * @brief 中间未覆写派生类 Mid（由子类 Leaf 覆写）、同基类另一未覆写派生类
     *        Mid2（由 Leaf2 覆写）与旁支 Other 共存后，在不动模板头文件的前提下
     *        增量删去 Other 与 Mid2、仅保留 Mid：增量重算必须使用持久化的真实静
     *        态接收者类型 Mid（绝不以虚方法声明类 Base 代替而把 Other/Leaf2 复
     *        活），且 call_sites、virtual_dispatch 边与模板旁路表和全量参照逐
     *        行等价。
     */
    void equiv_template_virtual_mid_unoverridden_shrink(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "tpl-virt-mid-shrink"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "tpl.hpp",
            "#pragma once\n"
            "struct Base {\n"
            "    virtual ~Base() = default;\n"
            "    virtual int run() const { return 0; }\n"
            "};\n"
            "struct Mid : Base {};\n"
            "struct Leaf : Mid {\n"
            "    int run() const override { return 1; }\n"
            "};\n"
            "struct Mid2 : Base {};\n"
            "struct Leaf2 : Mid2 {\n"
            "    int run() const override { return 2; }\n"
            "};\n"
            "struct Other : Base {\n"
            "    int run() const override { return 3; }\n"
            "};\n"
            "template <class T> const T* opaque_ref();\n"
            "template <class T>\n"
            "int invoke() { return opaque_ref<T>()->run(); }\n");
        write_file(
            tree / "user.cpp",
            "#include \"tpl.hpp\"\n"
            "int keep_all() { Leaf l; Leaf2 l2; Other o; return l.run() + "
            "l2.run() + o.run(); }\n"
            "int call_all() { return invoke<Mid>() + invoke<Mid2>() + "
            "invoke<Other>(); }\n");
        write_cdb_listing(tree, {"user.cpp"});

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "mid-shrink baseline indexes cleanly");
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "mid-shrink-baseline");

        // 仅改 user.cpp：删去 invoke<Other>() 与 invoke<Mid2>()，仅保留
        // invoke<Mid>()，tpl.hpp 不动。
        write_file(
            tree / "user.cpp",
            "#include \"tpl.hpp\"\n"
            "int keep_all() { Leaf l; Leaf2 l2; Other o; return l.run() + "
            "l2.run() + o.run(); }\n"
            "int call_all() { return invoke<Mid>(); }\n");
        const cg::graph::IndexSummary shrunk = index_tree(tree, db_inc);
        cg::test::check(
            r,
            shrunk.mode == "incremental" && shrunk.failed == 0
                && shrunk.stale == 1,
            "mid-shrink reparses only user.cpp");
        {
            const std::vector<db::CallSiteRow> sites =
                virtual_sites_of(db_inc, "invoke");
            cg::test::check(
                r,
                sites.size() == 1 && sites.front().callee_parent == "Base"
                    && sites.front().receiver_static.find("|Mid|")
                           != std::string::npos
                    && sites.front().receiver_static.find("|Base|")
                           == std::string::npos
                    && sites.front().receiver_static.find("|Mid2|")
                           == std::string::npos
                    && sites.front().candidates.find("|Leaf|run|")
                           != std::string::npos
                    && sites.front().candidates.find("|Other|run|")
                           == std::string::npos
                    && sites.front().candidates.find("|Leaf2|run|")
                           == std::string::npos,
                std::format(
                    "mid-shrink retains true static receiver Mid (not Base) "
                    "and only Leaf::run candidate (count={}, static='{}', "
                    "cands='{}')",
                    sites.size(),
                    sites.empty() ? std::string{}
                                  : sites.front().receiver_static,
                    sites.empty() ? std::string{} : sites.front().candidates));
        }
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "mid-shrink-after");
    }

    /**
     * @brief 调用点所在文件重写后，被调方（定义在未改动的头文件里）的形参槽跟着
     *        重算：被删调用点送进去的实参类型收回，只剩仍在调用的那一处送的类型。
     *        直连站点的被调方键列恒为空串，清除前捕获按回填的目标编号反查被调方，
     *        普通函数与函数模板两处被调方都要覆盖。
     */
    void equiv_callee_param_slot_after_caller_rewrite(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "callee-param-slot"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "callee.hpp",
            "#pragma once\n"
            "struct Shape { int area() const { return 0; } };\n"
            "struct Rect : Shape { int area() const { return 1; } };\n"
            "struct Oval : Shape { int area() const { return 2; } };\n"
            "inline int plain_sink(const Shape& s) { return s.area(); }\n"
            "template <class T>\n"
            "inline int tmpl_sink(const T& s) { return s.area(); }\n");
        write_file(
            tree / "a.cpp",
            "#include \"callee.hpp\"\n"
            "int keep() { Rect r; return plain_sink(r) + tmpl_sink(r); }\n");
        write_file(
            tree / "b.cpp",
            "#include \"callee.hpp\"\n"
            "int gone() { Oval o; return plain_sink(o) + tmpl_sink(o); }\n");
        write_cdb_listing(tree, {"a.cpp", "b.cpp"});

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "callee-param-slot baseline indexes cleanly");
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "callee-param-slot-baseline");

        // b.cpp 不再调用两个被调方；callee.hpp 与 a.cpp 未动。
        write_file(
            tree / "b.cpp",
            "#include \"callee.hpp\"\n"
            "int gone() { Oval o; return o.area(); }\n");
        const cg::graph::IndexSummary dropped = index_tree(tree, db_inc);
        cg::test::check(
            r,
            dropped.mode == "incremental" && dropped.failed == 0
                && dropped.stale == 1,
            "callee-param-slot drop calls reparses only b.cpp");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "callee-param-slot-dropped");
    }

    /** @brief 查询未解析调用表中指定被调源码文字的原因字符串（未命中返回空）。
     */
    [[nodiscard]]
    auto unresolved_reason_of_callee(
        const fs::path&  db_file,
        std::string_view callee_text) -> std::string
    {
        db::GraphStore store{db_file.string()};
        for (const db::UnresolvedCallRow& row : store.all_unresolved_calls())
        {
            if (row.callee_text == callee_text)
            {
                return row.reason;
            }
        }
        return {};
    }

    /**
     * @brief 主模板在“无已走过实例”与“有已走过实例”之间增量切换（模板头未动）
     *        时，模板体内指向项目外目标的依赖调用须同步在
     * dependent_uninstantiated 与 target_not_indexed 间切换，而同模板内非依赖的
     * target_not_indexed 行保持不变，每步均与全量参照逐行等价。
     */
    void equiv_template_external_unresolved_reason_transitions(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "tpl-ext-unres-reason-trans"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        const fs::path  ext = base / "ext";
        fs::create_directories(tree);
        fs::create_directories(ext);
        write_file(
            ext / "ext_str.hpp",
            "#pragma once\n"
            "namespace ext {\n"
            "struct string { explicit string(int) {} };\n"
            "}\n");
        write_file(
            tree / "tmpl.h",
            "#pragma once\n"
            "#include \"ext_str.hpp\"\n"
            "int missing_def(int x);\n"
            "template <class T>\n"
            "int parse_obj(const T& k) {\n"
            "    auto s = ext::string(k);\n"
            "    (void)s;\n"
            "    return missing_def(1);\n"
            "}\n");
        write_file(
            tree / "a.cpp",
            "#include \"tmpl.h\"\n"
            "int use_a() { return 0; }\n");

        const std::string ext_norm =
            cg::util::norm_path(fs::absolute(ext).generic_string());
        write_file(
            tree / "compile_commands.json",
            std::format(
                "[{{\"directory\":\".\",\"file\":\"a.cpp\","
                "\"command\":\"clang++ -std=c++23 -I\\\"{}\\\" -c a.cpp\"}}]",
                ext_norm));

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0
                && unresolved_reason_of_callee(db_inc, "ext::string")
                       == "dependent_uninstantiated"
                && unresolved_reason_of_callee(db_inc, "missing_def")
                       == "target_not_indexed",
            "ext-reason baseline: uninstantiated dependent call is "
            "dependent_uninstantiated and non-dependent is target_not_indexed");
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "ext-reason-base");

        // 无实例 -> 有已走过实例（tmpl.h 未动）：ext::string 刷新为
        // target_not_indexed。
        write_file(
            tree / "a.cpp",
            "#include \"tmpl.h\"\n"
            "int use_a() { return parse_obj(7); }\n");
        const cg::graph::IndexSummary gained = index_tree(tree, db_inc);
        cg::test::check(
            r,
            gained.mode == "incremental" && gained.failed == 0
                && gained.stale == 1
                && unresolved_reason_of_callee(db_inc, "ext::string")
                       == "target_not_indexed"
                && unresolved_reason_of_callee(db_inc, "missing_def")
                       == "target_not_indexed",
            "ext-reason gain instance switches ext::string to "
            "target_not_indexed");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "ext-reason-gained");

        // 有已走过实例 -> 无实例（tmpl.h 仍未动）：ext::string 翻回
        // dependent_uninstantiated，非依赖调用 missing_def 保持
        // target_not_indexed。
        write_file(
            tree / "a.cpp",
            "#include \"tmpl.h\"\n"
            "int use_a() { return 1; }\n");
        const cg::graph::IndexSummary lost = index_tree(tree, db_inc);
        cg::test::check(
            r,
            lost.mode == "incremental" && lost.failed == 0 && lost.stale == 1
                && unresolved_reason_of_callee(db_inc, "ext::string")
                       == "dependent_uninstantiated"
                && unresolved_reason_of_callee(db_inc, "missing_def")
                       == "target_not_indexed",
            "ext-reason drop instance flips ext::string back to "
            "dependent_uninstantiated while keeping missing_def as "
            "target_not_indexed");
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "ext-reason-lost");
    }

    /**
     * @brief 模板头文件保持不动时，增量删去整个含虚方法的类及其模板调用：
     *        阶段 A 删除死符号级联清空证据行前必须同步快照虚调用接收者表，
     *        使 call_sites 精确清除已死目标行且不污染存活目标的虚派发边出现
     *        次数，增量库与全量参照逐行一致（含分析面）。
     */
    void equiv_template_virtual_dead_class_drop(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "tpl-virt-dead-class"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);

        write_file(
            tree / "tpl.hpp",
            "#pragma once\n"
            "template <class T>\n"
            "int talk(const T& pet) {\n"
            "    return pet.speak();\n"
            "}\n");
        write_file(
            tree / "cat.hpp",
            "#pragma once\n"
            "struct Cat {\n"
            "    virtual ~Cat() = default;\n"
            "    virtual int speak() const { return 1; }\n"
            "};\n");
        write_file(
            tree / "dog.hpp",
            "#pragma once\n"
            "struct Dog {\n"
            "    virtual ~Dog() = default;\n"
            "    virtual int speak() const { return 2; }\n"
            "};\n");
        write_file(
            tree / "u_cat.cpp",
            "#include \"tpl.hpp\"\n"
            "#include \"cat.hpp\"\n"
            "int run_cat() { return talk(Cat{}); }\n");
        write_file(
            tree / "u_dog.cpp",
            "#include \"tpl.hpp\"\n"
            "#include \"dog.hpp\"\n"
            "int run_dog() { return talk(Dog{}); }\n");
        write_cdb_listing(tree, {"u_cat.cpp", "u_dog.cpp"});

        const fs::path                db_inc = base / "inc.db";
        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "virt-dead-class baseline indexes cleanly");
        {
            const std::vector<db::CallSiteRow> sites =
                virtual_sites_of(db_inc, "talk");
            cg::test::check(
                r,
                sites.size() == 2
                    && has_virtual_site_for_parent(sites, "Cat", "Cat")
                    && has_virtual_site_for_parent(sites, "Dog", "Dog"),
                "virt-dead-class baseline keeps both Cat::speak and "
                "Dog::speak");
        }
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "virt-dead-class-baseline");

        // 删去整个 struct Dog 及其模板调用，tpl.hpp 与 Cat 一侧保持不动
        // （保留对模板头的包含，避免触发包含关系变更扩张把 u_cat.cpp
        // 卷入后续重解，使模板头文件真正走非重写的删除前快照路径）。
        write_file(
            tree / "dog.hpp",
            "#pragma once\n"
            "inline int dog_removed() { return 0; }\n");
        write_file(
            tree / "u_dog.cpp",
            "#include \"tpl.hpp\"\n"
            "#include \"dog.hpp\"\n"
            "int run_dog() { return dog_removed(); }\n");

        const cg::graph::IndexSummary dropped = index_tree(tree, db_inc);
        cg::test::check(
            r,
            dropped.mode == "incremental" && dropped.failed == 0
                && dropped.stale == 1,
            "virt-dead-class drop reparses only u_dog.cpp");
        {
            const std::vector<db::CallSiteRow> sites =
                virtual_sites_of(db_inc, "talk");
            cg::test::check(
                r,
                sites.size() == 1
                    && has_virtual_site_for_parent(sites, "Cat", "Cat"),
                "virt-dead-class drop removes Dog::speak ghost site and keeps "
                "Cat::speak");
        }
        check_no_zero_vote_rows(r, db_inc);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "virt-dead-class-dropped");
    }

    /**
     * @brief 两个翻译单元各自在匿名命名空间定义同名虚类并共用同一模板虚调
     *        用点：目标虚方法携带含文件路径的真实符号唯一键，采集、合并与落
     *        库彻底隔离两个翻译单元的同名虚类；编译数据库正逆序建库逐行等价
     *        且两路虚派发边均不丢失；增量删去其一后与全量参照逐行一致。
     */
    void equiv_template_virtual_anon_ns_isolation(R& r)
    {
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "tpl-virt-anon-ns"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);

        write_file(
            tree / "tpl.hpp",
            "#pragma once\n"
            "template <class T>\n"
            "int talk(const T& pet) {\n"
            "    return pet.speak();\n"
            "}\n");
        const std::string a_with =
            "#include \"tpl.hpp\"\n"
            "namespace {\n"
            "struct Pet {\n"
            "    virtual ~Pet() = default;\n"
            "    virtual int speak() const { return 1; }\n"
            "};\n"
            "struct SubA : Pet {\n"
            "    int speak() const override { return 11; }\n"
            "};\n"
            "}\n"
            "int run_a() { Pet p; SubA s; return talk(p) + s.speak(); }\n";
        const std::string a_without =
            "#include \"tpl.hpp\"\n"
            "namespace {\n"
            "struct Pet {\n"
            "    virtual ~Pet() = default;\n"
            "    virtual int speak() const { return 1; }\n"
            "};\n"
            "struct SubA : Pet {\n"
            "    int speak() const override { return 11; }\n"
            "};\n"
            "}\n"
            "int run_a() { SubA s; return s.speak(); }\n";
        const std::string b_with =
            "#include \"tpl.hpp\"\n"
            "namespace {\n"
            "struct Pet {\n"
            "    virtual ~Pet() = default;\n"
            "    virtual int speak() const { return 2; }\n"
            "};\n"
            "struct SubB : Pet {\n"
            "    int speak() const override { return 22; }\n"
            "};\n"
            "}\n"
            "int run_b() { Pet p; SubB s; return talk(p) + s.speak(); }\n";
        write_file(tree / "a.cpp", a_with);
        write_file(tree / "b.cpp", b_with);

        write_cdb_listing(tree, {"a.cpp", "b.cpp"});
        const fs::path db_fwd = base / "fwd.db";
        const auto     fwd = index_tree(tree, db_fwd);
        write_cdb_listing(tree, {"b.cpp", "a.cpp"});
        const fs::path db_rev = base / "rev.db";
        const auto     rev = index_tree(tree, db_rev);
        cg::test::check(
            r,
            fwd.mode == "full" && fwd.failed == 0 && rev.mode == "full"
                && rev.failed == 0,
            "virt-anon-ns both compile database orders index full and clean");

        const std::string strip = cg::util::norm_path(tree.generic_string());
        expect_equal(r, db_fwd, db_rev, "virt-anon-ns", strip, strip);
        expect_analysis_equal(r, db_fwd, db_rev, "virt-anon-ns", strip, strip);
        for (const fs::path& db : {db_fwd, db_rev})
        {
            const std::vector<db::CallSiteRow> sites =
                virtual_sites_of(db, "talk");
            bool has_a = false;
            bool has_b = false;
            for (const db::CallSiteRow& cs : sites)
            {
                has_a =
                    has_a || cs.callee_key.find("a.cpp") != std::string::npos;
                has_b =
                    has_b || cs.callee_key.find("b.cpp") != std::string::npos;
            }
            cg::test::check(
                r,
                sites.size() == 2 && has_a && has_b,
                std::format(
                    "virt-anon-ns isolates a.cpp and b.cpp Pet::speak sites "
                    "(count={})",
                    sites.size()));
        }

        // 在正序库上增量删除 a.cpp 的模板调用，保持 tpl.hpp 与 b.cpp 不动。
        write_cdb_listing(tree, {"a.cpp", "b.cpp"});
        write_file(tree / "a.cpp", a_without);
        const cg::graph::IndexSummary dropped = index_tree(tree, db_fwd);
        cg::test::check(
            r,
            dropped.mode == "incremental" && dropped.failed == 0
                && dropped.stale == 1,
            "virt-anon-ns drop reparses only a.cpp");
        {
            const std::vector<db::CallSiteRow> sites =
                virtual_sites_of(db_fwd, "talk");
            cg::test::check(
                r,
                sites.size() == 1
                    && sites.front().callee_key.find("b.cpp")
                           != std::string::npos,
                "virt-anon-ns drop removes a.cpp site and preserves b.cpp "
                "site");
        }
        check_no_zero_vote_rows(r, db_fwd);
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_fwd,
            "virt-anon-ns-dropped");
    }

    const cg::test::Registrar reg_template_sameline_direct_and_dependent_call{
        "incr.equiv.template_sameline_direct_and_dependent_call",
        &equiv_template_sameline_direct_and_dependent_call};
    const cg::test::Registrar reg_tpl_ext_unres_reason_trans{
        "incr.equiv.template_external_unresolved_reason_transitions",
        &equiv_template_external_unresolved_reason_transitions};
    const cg::test::Registrar reg_callee_param_slot{
        "incr.equiv.callee_param_slot_after_caller_rewrite",
        &equiv_callee_param_slot_after_caller_rewrite};
    const cg::test::Registrar reg_template_virtual_site_callee_order{
        "incr.equiv.template_virtual_site_callee_order_independent",
        &equiv_template_virtual_site_callee_order_independent};
    const cg::test::Registrar reg_template_virtual_site_callee_add_drop{
        "incr.equiv.template_virtual_site_callee_add_drop",
        &equiv_template_virtual_site_callee_add_drop};
    const cg::test::Registrar reg_template_virtual_mid_unoverridden_shrink{
        "incr.equiv.template_virtual_mid_unoverridden_shrink",
        &equiv_template_virtual_mid_unoverridden_shrink};
    const cg::test::Registrar reg_template_virtual_dead_class_drop{
        "incr.equiv.template_virtual_dead_class_drop",
        &equiv_template_virtual_dead_class_drop};
    const cg::test::Registrar reg_template_virtual_anon_ns_isolation{
        "incr.equiv.template_virtual_anon_ns_isolation",
        &equiv_template_virtual_anon_ns_isolation};

    /** @brief 写入回调中转增量语料的 a.cpp：pad 个注释行使 lambda 行号平移。
     */
    void write_callback_relay_caller(const fs::path& tree, int pad)
    {
        std::string lines;
        for (int i = 0; i < pad; ++i)
        {
            lines += "// pad\n";
        }
        write_file(
            tree / "a.cpp",
            std::format(
                "#include \"relay.hpp\"\n"
                "int entry_a()\n"
                "{{\n"
                "{}"
                "    run_relay([] {{}});\n"
                "    return 0;\n"
                "}}\n",
                lines));
    }

    /**
     * @brief 回调目标键沿形参槽传播后在增量改动下的槽终态等价。
     *
     * @internal 头文件内联函数把回调形参转存局部并调用；两个读者各传一个
     *           lambda。改动一个读者的 lambda 行位后增量重算，槽终态、
     *           调用点与间接边必须与全量重建逐项一致。
     */
    void behavior_callback_relay_incremental(R& r)
    {
        if (cg::clang::driver_info().driver.empty())
        {
            cg::test::check(
                r,
                true,
                "callback relay incremental skipped: no clang driver");
            return;
        }
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "callback-relay"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "relay.hpp",
            "#pragma once\n"
            "#include <functional>\n"
            "using RelayCb = std::function<void()>;\n"
            "inline void run_relay(RelayCb cb)\n"
            "{\n"
            "    RelayCb local = std::move(cb);\n"
            "    local();\n"
            "}\n");
        write_file(
            tree / "b.cpp",
            "#include \"relay.hpp\"\n"
            "int entry_b() { run_relay([] {}); return 0; }\n");
        write_callback_relay_caller(tree, 0);
        write_cdb_listing(tree, {"a.cpp", "b.cpp"});
        const fs::path db_inc = base / "inc.db";

        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "callback relay baseline indexes full and clean");
        constexpr int baseline_lambda_line = 4;
        constexpr int shifted_pad = 2;
        write_callback_relay_caller(tree, shifted_pad);
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0
                && second.stale == 1,
            "callback relay caller edit reparses only the caller");
        {
            db::GraphStore    store{db_inc.string()};
            const std::string old_marker =
                std::format("/a.cpp:{}|", baseline_lambda_line);
            const std::string new_marker =
                std::format("/a.cpp:{}|", baseline_lambda_line + shifted_pad);
            bool has_old_target = false;
            bool has_new_target = false;
            for (const db::EdgeRow& e :
                 db::edges_of_type(store, db::EdgeType::IndirectCalls))
            {
                const auto dst = db::get_symbol(store, e.dst);
                if (!dst)
                {
                    continue;
                }
                if (dst->unique_key.find(old_marker) != std::string::npos)
                {
                    has_old_target = true;
                }
                if (dst->unique_key.find(new_marker) != std::string::npos)
                {
                    has_new_target = true;
                }
            }
            cg::test::check(
                r,
                has_new_target && !has_old_target,
                "callback relay incremental run replaces the shifted caller "
                "lambda target with the updated line-numbered target");
        }
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "callback-relay");
    }

    const cg::test::Registrar reg_callback_relay_incremental{
        "incr.equiv.callback_relay_target_delivery",
        &behavior_callback_relay_incremental};

    /** @brief 指定属主/变量名的槽终态是否含函数目标键。 */
    [[nodiscard]]
    auto slot_has_function_target(
        db::GraphStore&  store,
        std::string_view owner_needle,
        std::string_view var_name) -> bool
    {
        for (const db::AnalysisSlotRow& row : store.all_analysis_slots())
        {
            if (store.str_of(row.id.owner).find(owner_needle)
                    != std::string::npos
                && store.str_of(row.id.var) == var_name)
            {
                return store.type_set_text(row.type_ids).find("function||")
                       != std::string::npos;
            }
        }
        return false;
    }

    /**
     * @brief 跨文件全局回调写点被删后的槽终态增量等价。
     *
     * @internal 头文件定义内联全局回调变量，a.cpp 写入 lambda，b.cpp 的读者
     *           把全局回调作实参传入；删除 a.cpp 的写点后增量重算，读者
     *           形参槽不再保留旧目标，槽终态与全量重建一致。
     */
    void behavior_global_callback_write_deleted(R& r)
    {
        if (cg::clang::driver_info().driver.empty())
        {
            cg::test::check(
                r,
                true,
                "global callback write deletion skipped: no clang driver");
            return;
        }
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "global-callback-delete"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_file(
            tree / "global_cb.hpp",
            "#pragma once\n"
            "#include <functional>\n"
            "using GlobalCb = std::function<void()>;\n"
            "inline GlobalCb g_cb;\n");
        write_file(
            tree / "b.cpp",
            "#include \"global_cb.hpp\"\n"
            "void sink_global_cb(GlobalCb cb) { (void)cb; }\n"
            "void use_global_cb() { sink_global_cb(g_cb); }\n");
        write_file(
            tree / "a.cpp",
            "#include \"global_cb.hpp\"\n"
            "void set_global_cb()\n"
            "{\n"
            "    g_cb = [] {};\n"
            "}\n");
        write_cdb_listing(tree, {"a.cpp", "b.cpp"});
        const fs::path db_inc = base / "inc.db";

        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "global callback write baseline indexes full and clean");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                slot_has_function_target(store, "|sink_global_cb|", "cb"),
                "global callback write reaches the reader parameter slot");
        }
        write_file(
            tree / "a.cpp",
            "#include \"global_cb.hpp\"\n"
            "void set_global_cb()\n"
            "{\n"
            "}\n");
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0
                && second.stale == 1,
            "global callback write deletion reparses only a.cpp");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                !slot_has_function_target(store, "|sink_global_cb|", "cb"),
                "deleted global callback write clears the reader parameter "
                "slot");
        }
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "global-callback-delete");
    }

    const cg::test::Registrar reg_global_callback_write_deleted{
        "incr.equiv.global_callback_write_deleted",
        &behavior_global_callback_write_deleted};

    /** @brief 满足起点/终点片段与来源位的 callback_reg 边条数。 */
    [[nodiscard]]
    auto count_callback_reg_edges(
        db::GraphStore&  store,
        std::string_view src_needle,
        std::string_view dst_needle,
        std::uint32_t    attrs) -> int
    {
        int count = 0;
        for (const db::EdgeRow& e :
             db::edges_of_type(store, db::EdgeType::CallbackReg))
        {
            const auto src = db::get_symbol(store, e.src);
            const auto dst = db::get_symbol(store, e.dst);
            if (src && dst
                && src->unique_key.find(src_needle) != std::string::npos
                && dst->unique_key.find(dst_needle) != std::string::npos
                && e.attrs == attrs)
            {
                ++count;
            }
        }
        return count;
    }

    /** @brief 指定起点片段是否有任意 callback_reg 边。 */
    [[nodiscard]]
    auto has_any_callback_reg_edge_from(
        db::GraphStore&  store,
        std::string_view src_needle) -> bool
    {
        for (const db::EdgeRow& e :
             db::edges_of_type(store, db::EdgeType::CallbackReg))
        {
            const auto src = db::get_symbol(store, e.src);
            if (src && src->unique_key.find(src_needle) != std::string::npos)
            {
                return true;
            }
        }
        return false;
    }

    /** @brief 起点符号唯一键含指定片段的回调交付事实行数；实例片段非空时再
     *        只数实例编号含该片段的行。 */
    [[nodiscard]]
    auto count_callback_handoff_facts(
        db::GraphStore&  store,
        std::string_view src_needle,
        std::string_view inst_needle = {}) -> int
    {
        int count = 0;
        for (const db::CallbackHandoffRow& row :
             store.all_callback_handoff_sites())
        {
            const auto src = db::get_symbol(store, row.src_id);
            if (src && src->unique_key.find(src_needle) != std::string::npos
                && row.inst_usr.find(inst_needle) != std::string::npos)
            {
                ++count;
            }
        }
        return count;
    }

    /** @brief 全部 callback_reg 边都是单次出现且来源位非零。 */
    [[nodiscard]]
    auto callback_reg_edges_clean(db::GraphStore& store) -> bool
    {
        for (const db::EdgeRow& e :
             db::edges_of_type(store, db::EdgeType::CallbackReg))
        {
            if (e.occurrences != 1 || e.attrs == 0
                || (e.attrs & ~db::edge_attrs::callback_source_mask) != 0)
            {
                return false;
            }
        }
        return true;
    }

    /** @brief 写一个包含共享回调头文件的读者源文件。 */
    void write_closure_caller(
        const fs::path&  tree,
        std::string_view file_name,
        std::string_view entry_name,
        int              pad_lines,
        bool             keep_call)
    {
        std::string text = std::format(
            "#include \"relay_cb.hpp\"\nint {}()\n{{\n",
            entry_name);
        for (int i = 0; i < pad_lines; ++i)
        {
            text += "    // pad\n";
        }
        if (keep_call)
        {
            text += "    post_relay_cb([] {});\n";
        }
        text += "    return 0;\n}\n";
        write_file(tree / std::string{file_name}, text);
    }

    /** @brief 写共享回调头文件；store 为假时注册函数改成无行为空操作。 */
    void write_closure_header(const fs::path& tree, bool store)
    {
        write_file(
            tree / "relay_cb.hpp",
            store ? "#pragma once\n"
                    "#include <functional>\n"
                    "#include <utility>\n"
                    "using RelayCb = std::function<void()>;\n"
                    "inline RelayCb g_relay_cb;\n"
                    "inline void register_relay_cb(RelayCb cb) "
                    "{ g_relay_cb = std::move(cb); }\n"
                    "inline void post_relay_cb(RelayCb cb) "
                    "{ register_relay_cb(std::move(cb)); }\n"
                  : "#pragma once\n"
                    "#include <functional>\n"
                    "#include <utility>\n"
                    "using RelayCb = std::function<void()>;\n"
                    "inline RelayCb g_relay_cb;\n"
                    "inline void register_relay_cb(RelayCb cb) "
                    "{ (void)cb; }\n"
                    "inline void post_relay_cb(RelayCb cb) "
                    "{ register_relay_cb(std::move(cb)); }\n");
    }

    /**
     * @brief 转发闭包回调边在增量读者改写、删调用与头文件证据改写下的
     *        更新、清除与复活。
     *
     * @internal 共享头文件里的内联注册函数存储形参、转发函数把形参转交给它；
     *           两个读者各传一个 lambda。逐步验证增量后边与目标随条目替换
     *           更新、无重复与残留，且与全量重建逐表一致。
     */
    void behavior_callback_closure_incremental(R& r)
    {
        if (cg::clang::driver_info().driver.empty())
        {
            cg::test::check(
                r,
                true,
                "callback closure incremental skipped: no clang driver");
            return;
        }
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "callback-closure"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        write_closure_header(tree, true);
        write_closure_caller(tree, "a.cpp", "entry_a", 0, true);
        write_closure_caller(tree, "b.cpp", "entry_b", 0, true);
        write_cdb_listing(tree, {"a.cpp", "b.cpp"});
        const fs::path      db_inc = base / "inc.db";
        const std::uint32_t forwarded =
            db::edge_attrs::callback_source_forwarded;
        const std::uint32_t stored = db::edge_attrs::callback_source_stored;

        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "callback closure baseline indexes full and clean");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                count_callback_reg_edges(
                    store,
                    "|entry_a|",
                    "/a.cpp:4|",
                    forwarded)
                        == 1
                    && count_callback_reg_edges(
                           store,
                           "|entry_b|",
                           "/b.cpp:4|",
                           forwarded)
                           == 1
                    && count_callback_reg_edges(
                           store,
                           "|post_relay_cb|",
                           "/a.cpp:4|",
                           stored)
                           == 1
                    && count_callback_reg_edges(
                           store,
                           "|post_relay_cb|",
                           "/b.cpp:4|",
                           stored)
                           == 1
                    && callback_reg_edges_clean(store),
                "baseline connects outer post call sites with forwarded bits and "
                "inner register_route site with stored bits for both readers");
        }

        write_closure_caller(tree, "a.cpp", "entry_a", 2, true);
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0
                && second.stale == 1,
            "callback closure reader edit reparses only the edited reader");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                count_callback_reg_edges(
                    store,
                    "|entry_a|",
                    "/a.cpp:6|",
                    forwarded)
                        == 1
                    && count_callback_reg_edges(
                           store,
                           "|post_relay_cb|",
                           "/a.cpp:6|",
                           stored)
                           == 1
                    && count_callback_reg_edges(
                           store,
                           "",
                           "/a.cpp:4|",
                           forwarded)
                           == 0
                    && count_callback_reg_edges(store, "", "/a.cpp:4|", stored)
                           == 0
                    && count_callback_reg_edges(
                           store,
                           "|entry_b|",
                           "/b.cpp:4|",
                           forwarded)
                           == 1
                    && count_callback_reg_edges(
                           store,
                           "|post_relay_cb|",
                           "/b.cpp:4|",
                           stored)
                           == 1
                    && callback_reg_edges_clean(store),
                "reader edit replaces the shifted lambda targets without "
                "residual or duplicate edges");
        }
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "callback-closure-shift");

        write_closure_caller(tree, "a.cpp", "entry_a", 0, false);
        const cg::graph::IndexSummary third = index_tree(tree, db_inc);
        cg::test::check(
            r,
            third.mode == "incremental" && third.failed == 0
                && third.stale == 1,
            "callback closure call removal reparses only that reader");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                count_callback_reg_edges(store, "", "/a.cpp:", forwarded) == 0
                    && count_callback_reg_edges(store, "", "/a.cpp:", stored)
                           == 0
                    && count_callback_reg_edges(
                           store,
                           "|entry_b|",
                           "/b.cpp:4|",
                           forwarded)
                           == 1
                    && count_callback_reg_edges(
                           store,
                           "|post_relay_cb|",
                           "/b.cpp:4|",
                           stored)
                           == 1
                    && callback_reg_edges_clean(store),
                "removing a reader call clears only that reader's edges");
        }
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "callback-closure-remove");

        write_closure_header(tree, false);
        const cg::graph::IndexSummary fourth = index_tree(tree, db_inc);
        cg::test::check(
            r,
            fourth.mode == "incremental" && fourth.failed == 0
                && fourth.stale >= 1,
            "callback closure header evidence rewrite runs incrementally");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                count_callback_reg_edges(store, "", "", forwarded) == 0
                    && count_callback_reg_edges(store, "", "", stored) == 0
                    && callback_reg_edges_clean(store),
                "header evidence rewrite removes closure callback edges whose "
                "receiver no longer has callback behavior");
        }
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "callback-closure-header-noop");

        write_closure_header(tree, true);
        const cg::graph::IndexSummary fifth = index_tree(tree, db_inc);
        cg::test::check(
            r,
            fifth.failed == 0,
            "callback closure header restore indexes cleanly");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                count_callback_reg_edges(
                    store,
                    "|entry_b|",
                    "/b.cpp:4|",
                    forwarded)
                        == 1
                    && count_callback_reg_edges(
                           store,
                           "|post_relay_cb|",
                           "/b.cpp:4|",
                           stored)
                           == 1
                    && count_callback_reg_edges(store, "", "/a.cpp:", forwarded)
                           == 0
                    && count_callback_reg_edges(store, "", "/a.cpp:", stored)
                           == 0
                    && callback_reg_edges_clean(store),
                "restoring header behavior re-emits closure edges for the "
                "remaining reader without resurrecting removed calls");
        }
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "callback-closure-header-restore");
    }

    const cg::test::Registrar reg_callback_closure_incremental{
        "incr.equiv.callback_closure_edges",
        &behavior_callback_closure_incremental};

    /** @brief 写入跨翻译单元模板实例不对称场景的公共头文件。 */
    void write_cross_tu_overload_header(const fs::path& tree)
    {
        fs::create_directories(tree);
        write_file(
            tree / "dispatch_overload.hpp",
            "#pragma once\n"
            "#include <functional>\n"
            "using Callback = std::function<void()>;\n"
            "struct TagA {};\n"
            "struct TagB {};\n"
            "inline void impl_overload(TagA, Callback cb) { cb(); }\n"
            "inline void impl_overload(TagB, Callback cb) { (void)cb; }\n"
            "template <class Tag>\n"
            "void dispatch_overload(Tag tag, Callback cb)\n"
            "{\n"
            "    impl_overload(tag, cb);\n"
            "}\n"
            "template <class Tag>\n"
            "void other_dispatch(Tag tag, Callback cb)\n"
            "{\n"
            "    impl_overload(tag, cb);\n"
            "}\n");
    }

    /** @brief 写入同时实例化 TagA 与 TagB 的读者源文件。 */
    void write_cross_tu_overload_reader_a(const fs::path& tree)
    {
        write_file(
            tree / "a.cpp",
            "#include \"dispatch_overload.hpp\"\n"
            "void call_a() { dispatch_overload(TagA{}, [] {}); }\n"
            "void call_b() { dispatch_overload(TagB{}, [] {}); }\n");
    }

    /**
     * @brief 写入只实例化 TagA 的读者源文件。
     *
     * @param other_dispatch 为真时改调另一个同名形态的模板，用于观察增量
     *                       替换该条目证据行。
     */
    void write_cross_tu_overload_reader_b(
        const fs::path& tree,
        const bool      other_dispatch)
    {
        write_file(
            tree / "b.cpp",
            other_dispatch
                ? "#include \"dispatch_overload.hpp\"\n"
                  "void call_c()\n{\n    other_dispatch(TagA{}, [] {});\n}\n"
                : "#include \"dispatch_overload.hpp\"\n"
                  "void call_c()\n{\n    dispatch_overload(TagA{}, [] {});\n}\n");
    }

    /**
     * @brief 跨翻译单元实例化集合不对称时的回调证据与边归属。
     *
     * @internal 公共头文件定义模板与两个重载；a.cpp 同时实例化 TagA 与
     *           TagB，b.cpp 只实例化 TagA。验证 TagA 调用点各有转交边而
     *           TagB 调用点无边，交付事实表里 TagA 调用点各一行、TagB 零行，
     *           证据表保留三个条目行且按条目溯源；增量改 b.cpp 的调用点只替换
     *           b.cpp 条目的行，a.cpp 条目两行不变，事实表与全量重建逐行相同。
     */
    void behavior_callback_param_evidence_cross_tu_asymmetric(R& r)
    {
        if (cg::clang::driver_info().driver.empty())
        {
            cg::test::check(
                r,
                true,
                "callback evidence cross-TU asymmetric skipped: no clang "
                "driver");
            return;
        }
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "callback-evidence-cross-tu"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        write_cross_tu_overload_header(tree);
        write_cross_tu_overload_reader_a(tree);
        write_cross_tu_overload_reader_b(tree, false);
        write_cdb_listing(tree, {"a.cpp", "b.cpp"});
        const fs::path      db_inc = base / "inc.db";
        const std::uint32_t forwarded =
            db::edge_attrs::callback_source_forwarded;
        const int forwarded_mode = db::callback_param_mode_forwarded;

        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "cross-TU asymmetric callback evidence baseline indexes full and "
            "clean");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                count_callback_reg_edges(
                    store,
                    "|call_a|",
                    "operator()@L",
                    forwarded)
                        == 1
                    && count_callback_reg_edges(
                           store,
                           "|call_c|",
                           "operator()@L",
                           forwarded)
                           == 1
                    && !has_any_callback_reg_edge_from(store, "|call_b|"),
                "TagA call sites in both readers emit one forwarded callback "
                "edge while the TagB call site emits none");
            cg::test::check(
                r,
                count_callback_handoff_facts(store, "|call_a|") == 1
                    && count_callback_handoff_facts(store, "|call_c|") == 1
                    && count_callback_handoff_facts(store, "|call_b|") == 0
                    && count_callback_handoff_facts(store, "|call_a|", "TagB")
                           == 0,
                "handoff facts follow the edges: one TagA fact row per TagA "
                "call site and none for the TagB call site");
        }

        const std::vector<EvidenceProbeRow> initial =
            callback_evidence_rows(db_inc);
        std::vector<std::string> a_rows_before;
        std::int64_t             a_entry = 0;
        std::int64_t             b_entry = 0;
        int                      a_row_count = 0;
        int                      b_row_count = 0;
        bool                     row_payload_ok = true;
        for (const EvidenceProbeRow& row : initial)
        {
            if (row.owner_key.find("|dispatch_overload|") == std::string::npos
                || row.mode != forwarded_mode)
            {
                continue;
            }
            row_payload_ok =
                row_payload_ok && row.param_index == 1 && row.entry_id != 0
                && !row.inst_usr.empty()
                && row.related_key.find("|impl_overload|") != std::string::npos
                && row.related_param == 1 && row.related_inst_usr.empty();
            if (row.entry_file.ends_with("/a.cpp"))
            {
                ++a_row_count;
                a_rows_before.push_back(evidence_probe_signature(row));
                a_entry = row.entry_id;
            }
            else if (row.entry_file.ends_with("/b.cpp"))
            {
                ++b_row_count;
                b_entry = row.entry_id;
            }
        }
        cg::test::check(
            r,
            initial.size() == 3 && a_row_count == 2 && b_row_count == 1
                && a_entry != 0 && b_entry != 0 && a_entry != b_entry
                && row_payload_ok,
            "the asymmetric baseline keeps three evidence rows owned by the "
            "two entries, with source instance ids on every row");

        write_cross_tu_overload_reader_b(tree, true);
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0
                && second.stale == 1,
            "editing b.cpp reparses only the edited reader");
        {
            db::GraphStore store{db_inc.string()};
            cg::test::check(
                r,
                count_callback_reg_edges(
                    store,
                    "|call_a|",
                    "operator()@L",
                    forwarded)
                        == 1
                    && count_callback_reg_edges(
                           store,
                           "|call_c|",
                           "operator()@L",
                           forwarded)
                           == 1
                    && !has_any_callback_reg_edge_from(store, "|call_b|"),
                "changing the b.cpp template call keeps the TagA edges and "
                "still emits none for TagB");
            cg::test::check(
                r,
                count_callback_handoff_facts(store, "|call_a|") == 1
                    && count_callback_handoff_facts(store, "|call_c|") == 1
                    && count_callback_handoff_facts(store, "|call_b|") == 0,
                "the incremental batch rewrites the handoff facts with one row "
                "per TagA call site and none left over for the TagB call site");
        }
        const std::vector<EvidenceProbeRow> after =
            callback_evidence_rows(db_inc);
        std::vector<std::string> a_rows_after;
        int                      a_row_count_after = 0;
        int                      b_row_count_after = 0;
        std::int64_t             b_entry_after = 0;
        bool                     b_row_replaced = false;
        for (const EvidenceProbeRow& row : after)
        {
            if (row.mode != forwarded_mode)
            {
                continue;
            }
            if (row.entry_file.ends_with("/a.cpp")
                && row.owner_key.find("|dispatch_overload|")
                       != std::string::npos)
            {
                ++a_row_count_after;
                a_rows_after.push_back(evidence_probe_signature(row));
            }
            else if (row.entry_file.ends_with("/b.cpp"))
            {
                ++b_row_count_after;
                b_entry_after = row.entry_id;
                b_row_replaced =
                    row.owner_key.find("|other_dispatch|") != std::string::npos
                    && !row.inst_usr.empty()
                    && row.related_key.find("|impl_overload|")
                           != std::string::npos
                    && row.related_param == 1;
            }
        }
        std::ranges::sort(a_rows_before);
        std::ranges::sort(a_rows_after);
        cg::test::check(
            r,
            after.size() == 3 && a_row_count_after == 2
                && b_row_count_after == 1 && a_rows_after == a_rows_before
                && b_entry_after == b_entry && b_row_replaced,
            "incremental replacement touches only the b.cpp entry's evidence "
            "row while the a.cpp rows stay intact");
        compare_full_reference(r, base, tree, db_inc, "callback-inst-cross-tu");
    }

    const cg::test::Registrar reg_callback_param_evidence_cross_tu_asymmetric{
        "incr.callback_param_evidence.cross_tu_asymmetric",
        &behavior_callback_param_evidence_cross_tu_asymmetric};

    /**
     * @brief 写平台名单同名函数语料的源文件；shadow_name 为空时项目内没有同名
     *        函数，调用方直接调界外声明的 EnumWindows（形参类型是头文件里的
     *        那一种，lambda 随之换形）。
     */
    void write_platform_shadow_source(
        const fs::path&  tree,
        std::string_view shadow_name)
    {
        const bool  in_project = !shadow_name.empty();
        std::string text = "#include <platform_api.h>\n"
                           "static long on_crash(void*) { return 0; }\n";
        if (in_project)
        {
            text += std::format(
                "namespace fake {{\n"
                "int {0}(long (*cb)(void*), long) {{ return "
                "static_cast<int>(cb(nullptr)); }}\n"
                "}}\n"
                "void install_lambda() {{ fake::{0}([](void*) {{ return 0L; }}, "
                "0); }}\n"
                "void install_platform() {{ SetUnhandledExceptionFilter(&on_crash); "
                "}}\n"
                "void mixed_install() {{ SetUnhandledExceptionFilter(on_crash); "
                "fake::{0}(on_crash, 0); }}\n",
                shadow_name);
        }
        else
        {
            text +=
                "static int enum_fn(void*, long) { return 1; }\n"
                "void install_lambda() { EnumWindows([](void*, long) { return 1; "
                "}, 0); }\n"
                "void install_platform() { SetUnhandledExceptionFilter(&on_crash); "
                "}\n"
                "void mixed_install() { SetUnhandledExceptionFilter(on_crash); "
                "EnumWindows(enum_fn, 0); }\n";
        }
        write_file(tree / "cb.cpp", text);
    }

    /** @brief 指定调用者第一条调用点的解析面：被调是否声明在界外、解析出的
     *        被调符号名（未解析为空）。 */
    struct ShadowSiteResolution
    {
        bool        callee_external = false;
        std::string callee_name;
    };

    /** @brief 读出唯一键含指定片段的调用者的第一条调用点的解析面。 */
    [[nodiscard]]
    auto shadow_site_resolution(
        db::GraphStore&  store,
        std::string_view caller_needle) -> ShadowSiteResolution
    {
        for (const db::CallSiteRow& row : db::all_call_sites(store))
        {
            const auto caller = db::get_symbol(store, row.caller_id);
            if (!caller
                || caller->unique_key.find(caller_needle) == std::string::npos)
            {
                continue;
            }
            ShadowSiteResolution out;
            out.callee_external = row.callee_external;
            if (row.callee_id.has_value())
            {
                if (const auto callee = db::get_symbol(store, *row.callee_id))
                {
                    out.callee_name = callee->name;
                }
            }
            return out;
        }
        return {};
    }

    /**
     * @brief 平台名单同名函数改名或删除后的增量等价。
     *
     * @internal 树根之外的 sys 目录里放界外的接口声明（模拟系统头），项目内
     *           定义一个与名单接口同名、函数体调用形参的 fake::EnumWindows。
     *           逐步验证：改名后调用点仍解析成项目内函数、回调边仍只带被调用
     *           位；删除后调用方落到界外声明，调用点变为界外且不解析，回调边
     *           变为平台位。每一步增量库都与全量重建逐表一致。
     */
    void behavior_callback_platform_shadow_incremental(R& r)
    {
        if (cg::clang::driver_info().driver.empty())
        {
            cg::test::check(
                r,
                true,
                "platform shadow incremental skipped: no clang driver");
            return;
        }
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "callback-platform-shadow"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree);
        fs::create_directories(base / "sys");
        std::error_code ec;
        // 界外接口声明与夹具 callback_platform_shadow 用同一份头文件。
        fs::copy_file(
            fs::path{std::string_view{dispatch_fixture_dir}}
                / "callback_platform_shadow" / "sys" / "platform_api.h",
            base / "sys" / "platform_api.h",
            ec);
        cg::test::check(r, !ec, "platform shadow corpus seeded");
        write_platform_shadow_source(tree, "EnumWindows");
        write_cdb_listing(
            tree,
            {"cb.cpp"},
            {{.file = "cb.cpp",
              .command = "c++ -std=c++23 -I ../sys -c cb.cpp -o cb.o"}});
        const fs::path      db_inc = base / "inc.db";
        const std::uint32_t called = db::edge_attrs::callback_source_called;
        const std::uint32_t platform = db::edge_attrs::callback_source_platform;

        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "platform shadow baseline indexes full and clean");
        {
            db::GraphStore             store{db_inc.string()};
            const ShadowSiteResolution lambda_site =
                shadow_site_resolution(store, "|install_lambda|");
            const ShadowSiteResolution platform_site =
                shadow_site_resolution(store, "|install_platform|");
            cg::test::check(
                r,
                !lambda_site.callee_external
                    && lambda_site.callee_name == "EnumWindows"
                    && platform_site.callee_external
                    && platform_site.callee_name.empty()
                    && count_callback_reg_edges(
                           store,
                           "|install_lambda|",
                           "operator()@L",
                           called)
                           == 1
                    && count_callback_reg_edges(
                           store,
                           "|install_platform|",
                           "|on_crash|",
                           platform)
                           == 1
                    && count_callback_reg_edges(
                           store,
                           "|mixed_install|",
                           "|on_crash|",
                           platform | called)
                           == 1
                    && callback_reg_edges_clean(store),
                "baseline: the in-project same-name function resolves and hands "
                "off with the called bit while the outside declaration emits "
                "the platform bit");
        }

        write_platform_shadow_source(tree, "EnumerateWindows");
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0
                && second.stale == 1,
            "renaming the in-project same-name function reparses only cb.cpp");
        {
            db::GraphStore             store{db_inc.string()};
            const ShadowSiteResolution renamed =
                shadow_site_resolution(store, "|install_lambda|");
            cg::test::check(
                r,
                !renamed.callee_external
                    && renamed.callee_name == "EnumerateWindows"
                    && count_callback_reg_edges(
                           store,
                           "|install_lambda|",
                           "operator()@L",
                           called)
                           == 1
                    && count_callback_reg_edges(
                           store,
                           "|mixed_install|",
                           "|on_crash|",
                           platform | called)
                           == 1,
                "renamed: the in-project function still resolves and hands off "
                "with the called bit only");
        }
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "callback-platform-shadow-rename");

        write_platform_shadow_source(tree, "");
        const cg::graph::IndexSummary third = index_tree(tree, db_inc);
        cg::test::check(
            r,
            third.mode == "incremental" && third.failed == 0
                && third.stale == 1,
            "deleting the in-project same-name function reparses only cb.cpp");
        {
            db::GraphStore             store{db_inc.string()};
            const ShadowSiteResolution outside =
                shadow_site_resolution(store, "|install_lambda|");
            cg::test::check(
                r,
                outside.callee_external && outside.callee_name.empty()
                    && count_callback_reg_edges(
                           store,
                           "|install_lambda|",
                           "operator()@L",
                           called)
                           == 0
                    && count_callback_reg_edges(
                           store,
                           "|install_lambda|",
                           "operator()@L",
                           platform)
                           == 1
                    && count_callback_reg_edges(
                           store,
                           "|mixed_install|",
                           "|on_crash|",
                           platform)
                           == 1
                    && count_callback_reg_edges(
                           store,
                           "|mixed_install|",
                           "|enum_fn|",
                           platform)
                           == 1
                    && count_callback_reg_edges(
                           store,
                           "|mixed_install|",
                           "",
                           platform | called)
                           == 0
                    && callback_reg_edges_clean(store),
                "deleted: the callers fall through to the outside declaration, "
                "the site turns external and unresolved, and the edges carry "
                "the platform bit only");
        }
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "callback-platform-shadow-delete");
    }

    const cg::test::Registrar reg_callback_platform_shadow_incremental{
        "incr.equiv.callback_platform_shadow_incremental",
        &behavior_callback_platform_shadow_incremental};

    /** @brief 只改写树的编译数据库：主文件 cb.cpp 的包含路径换成指定目录。 */
    void rewrite_header_site_cdb(
        const fs::path&  tree,
        std::string_view include_dir)
    {
        write_cdb_listing(
            tree,
            {"cb.cpp"},
            {{.file = "cb.cpp",
              .command = std::format(
                  "c++ -std=c++23 -I {} -c cb.cpp -o cb.o",
                  include_dir)}});
    }

    /**
     * @brief 两个头文件站点（各是对一个名单接口的调用）都不界外，且库里没有
     *        callback_reg 边。
     */
    void expect_header_sites_in_project(
        R&               r,
        db::GraphStore&  store,
        std::string_view label)
    {
        const ShadowSiteResolution enum_site =
            shadow_site_resolution(store, "|install_enum|");
        const ShadowSiteResolution filter_site =
            shadow_site_resolution(store, "|install_filter|");
        cg::test::check(
            r,
            !enum_site.callee_external && !filter_site.callee_external
                && db::edges_of_type(store, db::EdgeType::CallbackReg).empty(),
            std::format(
                "[{}] the header sites are not external and no callback_reg "
                "edge exists",
                label));
    }

    /**
     * @brief 调用点在头文件里、只改编译命令的包含路径时，站点的被调是否界外随
     *        重新采集更新，回调边与全量重建一致。
     *
     * @internal 调用点所在的 calls.h 与包含它的 cb.cpp 内容全程不变；头文件
     *           platform_api.h 有两份同名副本（项目内的 vendor 目录、树根之外的
     *           sys 目录），声明同一组名单接口，每一步只改写编译命令里的包含
     *           路径。站点行不在重写集里（重写集只沿“谁包含我”的方向扩展），
     *           cb.cpp 重新解析时同一站点撞上唯一键，callee_external 靠撞键路径
     *           更新成这次采集的值。逐步验证：界内声明时两位都是 0、没有平台
     *           边；换成界外声明后两位都是 1、出平台边；换回界内后恢复；什么都
     *           不改再跑一次结果不变。每一步增量库都与全量重建逐表一致。
     */
    void equiv_callback_header_site_cmd_change(R& r)
    {
        if (cg::clang::driver_info().driver.empty())
        {
            cg::test::check(
                r,
                true,
                "header site command change skipped: no clang driver");
            return;
        }
        cg::test::ScratchDir scratch{
            fs::path{"ccg-incr-scratch"} / "callback-header-site-cmd"};
        const fs::path& base = scratch.base;
        const fs::path  tree = base / "tree";
        fs::create_directories(tree / "vendor");
        fs::create_directories(base / "sys");
        std::error_code ec;
        // 界外与项目内的两份声明用夹具 callback_platform_shadow
        // 的同一份头文件。
        const fs::path api_header =
            fs::path{std::string_view{dispatch_fixture_dir}}
            / "callback_platform_shadow" / "sys" / "platform_api.h";
        fs::copy_file(api_header, base / "sys" / "platform_api.h", ec);
        const bool outside_copied = !ec;
        fs::copy_file(api_header, tree / "vendor" / "platform_api.h", ec);
        cg::test::check(r, outside_copied && !ec, "header site corpus seeded");
        write_file(
            tree / "calls.h",
            "#pragma once\n"
            "#include <platform_api.h>\n"
            "static int  enum_fn(void*, long) { return 1; }\n"
            "static long on_crash(void*) { return 0; }\n"
            "inline void install_enum() { EnumWindows(enum_fn, 0); }\n"
            "inline void install_filter() { SetUnhandledExceptionFilter(&on_crash); }\n");
        write_file(
            tree / "cb.cpp",
            "#include \"calls.h\"\n"
            "void use() { install_enum(); install_filter(); }\n");
        rewrite_header_site_cdb(tree, "vendor");
        const fs::path      db_inc = base / "inc.db";
        const std::uint32_t platform = db::edge_attrs::callback_source_platform;

        const cg::graph::IndexSummary first = index_tree(tree, db_inc);
        cg::test::check(
            r,
            first.mode == "full" && first.failed == 0,
            "header site command change baseline indexes full and clean");
        {
            db::GraphStore store{db_inc.string()};
            expect_header_sites_in_project(r, store, "baseline");
        }

        rewrite_header_site_cdb(tree, "../sys");
        const cg::graph::IndexSummary second = index_tree(tree, db_inc);
        cg::test::check(
            r,
            second.mode == "incremental" && second.failed == 0
                && second.stale == 1,
            "switching the include path to the outside declaration reparses "
            "only cb.cpp");
        {
            db::GraphStore             store{db_inc.string()};
            const ShadowSiteResolution enum_site =
                shadow_site_resolution(store, "|install_enum|");
            const ShadowSiteResolution filter_site =
                shadow_site_resolution(store, "|install_filter|");
            cg::test::check(
                r,
                enum_site.callee_external && filter_site.callee_external
                    && count_callback_reg_edges(
                           store,
                           "|install_enum|",
                           "|enum_fn|",
                           platform)
                           == 1
                    && count_callback_reg_edges(
                           store,
                           "|install_filter|",
                           "|on_crash|",
                           platform)
                           == 1
                    && callback_reg_edges_clean(store),
                "[outside] the header sites turn external and emit the "
                "platform edges");
        }
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "header-site-cmd-outside");

        rewrite_header_site_cdb(tree, "vendor");
        const cg::graph::IndexSummary third = index_tree(tree, db_inc);
        cg::test::check(
            r,
            third.mode == "incremental" && third.failed == 0
                && third.stale == 1,
            "switching the include path back reparses only cb.cpp");
        {
            db::GraphStore store{db_inc.string()};
            expect_header_sites_in_project(r, store, "back inside");
        }
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "header-site-cmd-back-inside");

        const cg::graph::IndexSummary fourth = index_tree(tree, db_inc);
        cg::test::check(
            r,
            fourth.skipped == first.tus && fourth.stale == 0
                && fourth.failed == 0,
            std::format(
                "an unchanged tree reparses nothing (skipped {}, stale {})",
                fourth.skipped,
                fourth.stale));
        {
            db::GraphStore store{db_inc.string()};
            expect_header_sites_in_project(r, store, "no delta");
        }
        compare_full_analysis_reference(
            r,
            base,
            tree,
            db_inc,
            "header-site-cmd-no-delta");
    }

    const cg::test::Registrar reg_callback_header_site_cmd_change{
        "incr.equiv.callback_header_site_cmd_change",
        &equiv_callback_header_site_cmd_change};

} // namespace

extern "C++" int main() { return cg::test::run_all(); }
