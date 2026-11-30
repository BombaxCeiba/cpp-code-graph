/**
 * @module cg.clang.bmi.scan
 *
 * @brief 模块依赖扫描：clang-scan-deps 的 P1689 输出解析、整批与逐单元
 * 扫描、头单元文本探测、经典消费者的头单元导入降级。
 */
export module cg.clang.bmi.scan;

import std;
import cg.util;
import cg.clang.driver;
import cg.clang.tu;
import cg.clang.compile_db;
import cg.clang.bmi.model;
import cg.clang.bmi.toolchain;
import cg.clang.bmi.switches;

export namespace cg::clang
{

    namespace detail
    {

        /**
         * @brief 输出中首条形似诊断的行（失败文本）；error 行优先，输出无
         * 可用内容时为 ""。
         */
        [[nodiscard]]
        auto first_line_of(std::string_view text) -> std::string
        {
            std::string best;
            std::size_t at = 0;
            while (at < text.size())
            {
                std::size_t end = text.find('\n', at);
                if (end == std::string_view::npos)
                {
                    end = text.size();
                }
                std::string_view line = text.substr(at, end - at);
                at = end + 1;
                while (!line.empty()
                       && (line.front() == ' ' || line.front() == '\r'))
                {
                    line.remove_prefix(1);
                }
                if (line.empty())
                {
                    continue;
                }
                if (best.empty())
                {
                    best = std::string{line.substr(0, 200)};
                }
                if (line.find("error:") != std::string_view::npos)
                {
                    best = std::string{line.substr(0, 200)};
                    break;
                }
            }
            return best;
        }

        /**
         * @brief P1689 输出的单个规则对象解码为扫描规则。
         *
         * @internal -format=p1689 的规则对象不携带翻译单元的 file 键（只带
         * primary-output/provides/requires），归属经 primary-output 回显：
         * 发射体给每条编译命令注入 -o <输入路径>，扫描器把它原样回显为
         * primary-output。
         */
        [[nodiscard]]
        auto scan_rule_from_unit(const cg::util::json::ValueView& unit)
            -> ScanRule
        {
            ScanRule rule;
            if (const auto f = unit.get("file"); f && f->is_string())
            {
                rule.file = cg::util::norm_path(*f->as_string());
            }
            if (rule.file.empty())
            {
                if (const auto po = unit.get("primary-output");
                    po && po->is_string())
                {
                    rule.file = cg::util::norm_path(*po->as_string());
                }
            }
            if (const auto provides = unit.get("provides");
                provides && provides->is_array())
            {
                for (std::size_t i = 0; i < provides->size(); ++i)
                {
                    const auto p = provides->at(i);
                    if (!p || !p->is_object())
                    {
                        continue;
                    }
                    ScanProvide provide;
                    if (const auto v = p->get("logical-name");
                        v && v->is_string())
                    {
                        provide.name = std::string{*v->as_string()};
                    }
                    if (const auto v = p->get("source-path");
                        v && v->is_string())
                    {
                        provide.source = cg::util::norm_path(*v->as_string());
                    }
                    if (const auto v = p->get("is-interface");
                        v && v->is_bool())
                    {
                        provide.is_interface = *v->as_bool();
                    }
                    if (!provide.name.empty())
                    {
                        rule.provides.push_back(std::move(provide));
                    }
                }
            }
            if (const auto requires_list = unit.get("requires");
                requires_list && requires_list->is_array())
            {
                for (std::size_t i = 0; i < requires_list->size(); ++i)
                {
                    const auto rq = requires_list->at(i);
                    if (!rq || !rq->is_object())
                    {
                        continue;
                    }
                    ScanRequire require;
                    if (const auto v = rq->get("logical-name");
                        v && v->is_string())
                    {
                        require.name = std::string{*v->as_string()};
                    }
                    if (const auto v = rq->get("source-path");
                        v && v->is_string())
                    {
                        require.source = cg::util::norm_path(*v->as_string());
                    }
                    if (!require.name.empty())
                    {
                        rule.requires_names.push_back(std::move(require));
                    }
                }
            }
            return rule;
        }

        /**
         * @brief 解析 P1689 make 格式的扫描输出。
         *
         * "rules"（修订 0）或 "translation-units"（修订 1 形状）各携带
         * provides/requires。畸形文本产出空向量（调用方逐文件降级——绝不把
         * 语法错误信号当作 rc 采信）。
         */
        [[nodiscard]]
        auto parse_p1689(const std::string& text) -> std::vector<ScanRule>
        {
            namespace json = cg::util::json;
            std::vector<ScanRule> out;
            try
            {
                const json::Document doc = json::Document::parse(text);
                const auto           root = doc.root();
                if (!root.is_object())
                {
                    return out;
                }
                if (const auto rules = root.get("rules");
                    rules && rules->is_array())
                {
                    for (std::size_t i = 0; i < rules->size(); ++i)
                    {
                        if (const auto r = rules->at(i); r && r->is_object())
                        {
                            out.push_back(scan_rule_from_unit(*r));
                        }
                    }
                }
                else if (
                    const auto tus = root.get("translation-units");
                    tus && tus->is_array())
                {
                    for (std::size_t i = 0; i < tus->size(); ++i)
                    {
                        if (const auto t = tus->at(i); t && t->is_object())
                        {
                            out.push_back(scan_rule_from_unit(*t));
                        }
                    }
                }
            }
            catch (const std::exception&)
            {
                return std::vector<ScanRule>{};
            }
            return out;
        }

        /**
         * @brief TU 文本书写的头单元 import 声明（名去引号、文件序）。
         *
         * @internal P1689 扫描不在规则的 requires 中报告头单元（实测：
         * `import "test.h";` 产出仅有 provides 的规则），故降级为 include 的
         * 检测经与 import_rewrite_overlay 同源的词法扫描器读源（含多行
         * import）。缓冲必须具名、不是调用点临时对象：扫描器返回刺入此文本
         * 的 string_view，按值传入的临时对象在范围初始化完整表达式末尾死
         * 亡——在循环体拷贝名字之前就被释放（MSVC 调试堆把已释放内存擦成
         * 0xdd，把 clang 上发布分配器的运气暴露出来）。
         */
        [[nodiscard]]
        auto text_header_unit_imports(const std::string& file)
            -> std::vector<std::string>
        {
            const auto bytes = cg::util::read_text_file(file);
            if (!bytes.has_value())
            {
                return {};
            }
            // 缓冲必须具名（注释见上）：扫描器返回刺入此文本的 string_view。
            const std::string        text = std::move(*bytes);
            std::vector<std::string> out;
            for (const ImportDeclSite& site : scan_import_decls(text))
            {
                if (site.is_header)
                {
                    out.emplace_back(site.name);
                }
            }
            return out;
        }

        /**
         * @brief P1689 require 名是否头单元：头单元逻辑名就是头路径拼写。
         */
        [[nodiscard]]
        auto looks_like_header_unit(const std::string& name) -> bool
        {
            if (name.size() >= 2
                && (name.front() == '"' || name.front() == '<'))
            {
                return true;
            }
            constexpr std::string_view ext[] =
                {".h", ".hh", ".hpp", ".hxx", ".inl"};
            for (const std::string_view e : ext)
            {
                if (name.ends_with(e))
                {
                    return true;
                }
            }
            return false;
        }

        /**
         * @brief TU 文本是否携带解析进 STL 本体根之一的 `#include`——混合 TU
         * 探测器。
         *
         * @internal 工具集 include/atlmfc 才算，SDK 不算（`<windows.h>` 一类
         * 非 STL 头与 import std 混用无碍）。这样的 TU 在 MSVC 地绝不可被投
         * 喂 std.pcm：pcm 导出的 std:: 模板与文本包含的 STL 定义冲突。
         */
        [[nodiscard]]
        auto text_has_stl_include(
            const std::string&              file,
            const std::vector<std::string>& roots) -> bool
        {
            namespace fs = std::filesystem;
            if (roots.empty())
            {
                return false;
            }
            std::ifstream in{fs::path{file}, std::ios::binary};
            if (!in)
            {
                return false;
            }
            std::string     line;
            std::error_code ec;
            while (std::getline(in, line))
            {
                const std::size_t at = line.find("#include");
                if (at == std::string::npos)
                {
                    continue;
                }
                std::size_t k = at + 8;
                while (k < line.size() && (line[k] == ' ' || line[k] == '\t'))
                {
                    ++k;
                }
                if (k >= line.size() || (line[k] != '<' && line[k] != '"'))
                {
                    continue;
                }
                const char        close = line[k] == '<' ? '>' : '"';
                const std::size_t shut = line.find(close, k + 1);
                if (shut == std::string::npos)
                {
                    continue;
                }
                const std::string name = line.substr(k + 1, shut - k - 1);
                if (name.empty() || name.contains('/'))
                {
                    continue; // 相对路径是项目头，不是 STL
                }
                for (const std::string& root : roots)
                {
                    if (fs::is_regular_file(
                            fs::path{root} / fs::path{name},
                            ec))
                    {
                        return true;
                    }
                }
            }
            return false;
        }

    } // namespace detail

    /**
     * @brief 经典源文件是否携带 import 形行——决定哪些非模块 TU 需要
     * 逐文件 P1689 扫描、编译数据库路线上哪些记录条目不能逐字重放的
     * 廉价预过滤器（只有 import 的消费者需要合成投喂）。
     *
     * 导出给 CLI 路由层与索引器的投喂缺席守卫。
     */
    [[nodiscard]]
    auto text_has_import(const std::string& file) -> bool
    {
        std::ifstream in{std::filesystem::path{file}, std::ios::binary};
        if (!in)
        {
            return false;
        }
        std::string line;
        while (std::getline(in, line))
        {
            std::size_t at = 0;
            while (at < line.size()
                   && (line[at] == ' ' || line[at] == '\t' || line[at] == '\r'))
            {
                ++at;
            }
            std::string_view rest{line.data() + at, line.size() - at};
            if (rest.starts_with("export "))
            {
                rest.remove_prefix(7);
                while (!rest.empty() && rest.front() == ' ')
                {
                    rest.remove_prefix(1);
                }
            }
            if (rest.starts_with("import ") || rest.starts_with("import\t"))
            {
                return true;
            }
        }
        return false;
    }

    namespace detail
    {

        [[nodiscard]]
        auto run_p1689_scan(
            const std::string&                           root,
            const std::string&                           argv0,
            const std::string&                           scan_deps,
            const std::vector<std::string>&              files,
            bool                                         module_units_batch,
            const std::vector<std::vector<std::string>>& flags_per_file)
            -> P1689Scan
        {
            namespace fs = std::filesystem;
            namespace json = cg::util::json;
            json::Array db;
            for (std::size_t i = 0; i < files.size(); ++i)
            {
                json::Object entry;
                entry.set("directory", root.empty() ? "." : root);
                json::Array argv_json;
                argv_json.add(argv0);
                for (const std::string& a : flags_per_file[i])
                {
                    argv_json.add(a);
                }
                if (module_units_batch)
                {
                    argv_json.add("-x");
                    argv_json.add("c++-module");
                }
                argv_json.add("-o");
                argv_json.add(files[i]);
                argv_json.add(files[i]);
                entry.set("arguments", std::move(argv_json));
                entry.set("file", files[i]);
                db.add(std::move(entry));
            }
            const std::string db_path = (fs::temp_directory_path()
                                         / std::format(
                                             "ccg-scan-{}.json",
                                             std::chrono::steady_clock::now()
                                                 .time_since_epoch()
                                                 .count()))
                                            .generic_string();
            {
                std::ofstream of{fs::path{db_path}, std::ios::binary};
                of << json::stringify(std::move(db));
            }
            const detail::ProcResult r = detail::run_tool(
                scan_deps,
                {"-compilation-database=" + db_path, "-format=p1689"});
            std::error_code ec;
            fs::remove(fs::path{db_path}, ec);
            P1689Scan out;
            out.err = r.started
                          ? detail::first_line_of(r.err.empty() ? r.out : r.err)
                          : std::string{"spawn failed"};
            if (!r.started)
            {
                return out;
            }
            out.rules = detail::parse_p1689(r.out);
            return out;
        }

        /**
         * @brief 头单元降级面：P1689 requires 中的头单元名剥去定界符进
         *        overlay，文本书写的头单元导入并集进 overlay。
         *
         * @internal classic 降级通道与 apply_degrade_rules 的头单元半边
         *           是同一策略：P1689 规则的 requires 不报告头单元，头
         *           单元名单一律走文本扫描并与规则面并集。requires 名
         *           的定界符（引号/尖括号）是 P1689 逻辑名拼写，overlay
         *           面要的是去定界符的包含路径。
         */
        auto attach_header_unit_overlay(
            CompileCommand&                 cc,
            const std::vector<ScanRequire>& reqs) -> void
        {
            for (const ScanRequire& rq : reqs)
            {
                if (looks_like_header_unit(rq.name))
                {
                    cc.overlay.header_unit_includes = true;
                    std::string name = rq.name;
                    if (name.size() >= 2
                        && ((name.front() == '"' && name.back() == '"')
                            || (name.front() == '<' && name.back() == '>')))
                    {
                        name = name.substr(1, name.size() - 2);
                    }
                    cc.overlay_imports.push_back(std::move(name));
                }
            }
            for (const std::string& name : text_header_unit_imports(cc.file))
            {
                cc.overlay.header_unit_includes = true;
                cg::util::push_unique(cc.overlay_imports, name);
            }
        }

        /**
         * @brief 纯头单元语料的 classic 降级半边（零命名模块单元通道）。
         *
         * @internal module_units 为空时 self_build_modules 无 BMI DAG 可
         *           建、无 std 可投喂，但 classic TU 文本书写的
         *           `import "x.hpp";` 仍需降级为 #include（与
         *           apply_degrade_rules 的头单元半边同一策略），否则 TU
         *           对裸 argv 解析必败（"not known to be a header
         *           unit"）。扫描规则门槛沿用 classic 半边：有 P1689 规则
         *           才进降级（规则的 requires 不报告头单元，头单元名单走
         *           文本扫描）；std 伞头半边依赖模块 DAG（nodes），本通道
         *           恒无节点、整段不适用。requires 逐名入 scan_imports
         *           （失败 TU 的 imports 行兜底），头单元拼写去引号后与
         *           文本扫描结果并集进 overlay_imports。待扫清单一次批发
         *           射（每文件单发子进程是 N 次启动加 N 次临时 json 落
         *           盘的固定开销），规则按归属映射回条目。
         *
         * @param opt        自建选项（root/std 值/db 路线标记）。
         * @param argv0      扫描命令首 token（驱动器）。
         * @param scan_deps  clang-scan-deps 可执行路径。
         * @param classic    经典编译命令（就地增强：overlay 与 imports 面）。
         * @param import_face classic 中文本携带 import 的条目（预判收
         *                    集，降级只扫它们；指针指向 classic 的元素，
         *                   classic 在本函数内不被增删）。
         * @return 被（至少）附着了头单元降级的条目数。
         */
        auto degrade_classic_header_unit_imports(
            const SelfBuildOptions&                   opt,
            const std::string&                        argv0,
            const std::string&                        scan_deps,
            std::vector<CompileCommand>&              classic,
            const std::vector<const CompileCommand*>& import_face)
            -> std::size_t
        {
            std::vector<std::string>              files;
            std::vector<std::vector<std::string>> flags_per_file;
            files.reserve(import_face.size());
            flags_per_file.reserve(import_face.size());
            for (const CompileCommand* cc : import_face)
            {
                std::vector<std::string> flags;
                if (opt.db_mode)
                {
                    // P1689 伪预处理只关心模块语法；记录 argv 剥掉 MSVC
                    // 模块开关后作扫描旗标（gnu 方言下为恒等操作）。
                    flags = detail::strip_msvc_module_switches(cc->argv).argv;
                }
                else
                {
                    flags.emplace_back(std::format("-std={}", opt.std_value));
                    if (!opt.root.empty())
                    {
                        flags.emplace_back("-I");
                        flags.push_back(opt.root);
                    }
                }
                files.push_back(cg::util::norm_path(cc->file));
                flags_per_file.push_back(std::move(flags));
            }
            cg::util::StringMap<ScanRule> classic_rules;
            {
                // 纯头单元条目的 primary-output 回显为空（TU 无模块产
                // 出，扫描器不回显注入的 -o 名）：条数与待扫清单相符时
                // 按输入序对齐规则，恢复逐条发射时代"单发即归属"的语
                // 义；条数不符（输出被截断/解析丢行）时仅收回显非空
                // 的规则，宁缺勿错归。
                std::vector<ScanRule> rules = detail::run_p1689_scan(
                                                  opt.root,
                                                  argv0,
                                                  scan_deps,
                                                  files,
                                                  false,
                                                  flags_per_file)
                                                  .rules;
                const bool            positional = rules.size() == files.size();
                for (std::size_t i = 0; i < rules.size(); ++i)
                {
                    if (rules[i].file.empty())
                    {
                        if (!positional)
                        {
                            continue;
                        }
                        rules[i].file = files[i];
                    }
                    classic_rules.emplace(rules[i].file, std::move(rules[i]));
                }
            }
            std::size_t touched = 0;
            for (CompileCommand& cc : classic)
            {
                const auto rit =
                    classic_rules.find(cg::util::norm_path(cc.file));
                if (rit == classic_rules.end())
                {
                    continue; // 无扫描规则：不是模块消费者，维持原样
                }
                const bool before = cc.overlay.header_unit_includes;
                for (const ScanRequire& rq : rit->second.requires_names)
                {
                    cc.scan_imports.push_back(rq.name);
                }
                attach_header_unit_overlay(cc, rit->second.requires_names);
                if (!before && cc.overlay.header_unit_includes)
                {
                    ++touched;
                }
            }
            return touched;
        }

        /**
         * @brief 按源路径归属把扫描规则映射回待扫单元表。
         */
        inline void populate_unit_rules(
            const std::vector<ScanRule>&    rules,
            const std::vector<std::string>& scan_units,
            cg::util::StringMap<ScanRule>&  rule_of_unit)
        {
            rule_of_unit.clear();
            cg::util::StringMap<ScanRule> by_source;
            for (const ScanRule& rule : rules)
            {
                for (const ScanProvide& p : rule.provides)
                {
                    if (!p.source.empty())
                    {
                        by_source.emplace(p.source, rule);
                    }
                }
            }
            for (const std::string& unit : scan_units)
            {
                if (const auto it = by_source.find(unit); it != by_source.end())
                {
                    rule_of_unit.emplace(unit, it->second);
                }
            }
        }

    } // namespace detail
} // namespace cg::clang
