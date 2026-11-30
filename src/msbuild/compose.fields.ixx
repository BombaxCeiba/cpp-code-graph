module;
// 经典流头预热：本单元实例化 std::istringstream（AdditionalOptions 的
// 空白切词走字符串流），std 模块的导出声明面单独不足。
#include <istream>
#include <sstream>

/**
 * @module cg.msbuild.compose.fields
 *
 * @brief 组装器的字段面小函数：一个 TU 的回放终值视图、披露日记的
 *        写口、列表与空白切分、文件名形态判定、三态布尔开关的追加、
 *        语言标准与警告级的开关拼写映射、已知不进命令行的字段披露。
 *
 * @internal 名字都在 cg::msbuild::compose::detail，只给同族的合成流程
 *           单元使用；组装纪律见 cg.msbuild.compose 的模块说明。
 */
export module cg.msbuild.compose.fields;

import std;
import cg.util;
import cg.msbuild.compose.model;

export namespace cg::msbuild::compose
{

    namespace detail
    {

        /** 披露日记的便捷写行。 */
        class DiarySink
        {
        public:
            explicit DiarySink(ComposeDiary* diary) : diary_{diary} {}
            void note(std::string_view line) const
            {
                if (diary_ != nullptr)
                {
                    diary_->notes.emplace_back(line);
                }
            }

        private:
            ComposeDiary* diary_;
        };

        /** 一个 TU 的回放终值视图：itemdef 基线 + tus[] 的 diff 覆盖。 */
        class TuValues
        {
        public:
            TuValues(
                const cg::util::json::ValueView& item_definition,
                const cg::util::json::ValueView& tu_diff)
                : item_definition_{item_definition}, tu_diff_{tu_diff}
            {
            }

            /** 按字段表行取回放终值（diff 命中优先，缺省回 itemdef，
             *  再缺省空串——与垫片侧回放自检同一口径）。 */
            [[nodiscard]]
            auto value(const TuField& field) const -> std::string
            {
                if (tu_diff_.is_object())
                {
                    if (const auto v = tu_diff_.get(field.tu_key);
                        v && v->is_string())
                    {
                        return std::string{*v->as_string()};
                    }
                }
                if (item_definition_.is_object())
                {
                    if (const auto v = item_definition_.get(field.msb_key);
                        v && v->is_string())
                    {
                        return std::string{*v->as_string()};
                    }
                }
                return {};
            }

        private:
            const cg::util::json::ValueView& item_definition_;
            const cg::util::json::ValueView& tu_diff_;
        };

        /** 按字段表行从任意对象视图取字符串成员（top_props 提炼用）。 */
        [[nodiscard]]
        auto obj_str(const cg::util::json::ValueView& obj, std::string_view key)
            -> std::string
        {
            if (obj.is_object())
            {
                if (const auto v = obj.get(key); v && v->is_string())
                {
                    return std::string{*v->as_string()};
                }
            }
            return {};
        }

        /** metadata 的 ';' 列表拆分（MSBuild 列表语义：空段丢弃）。 */
        [[nodiscard]]
        auto split_list(std::string_view raw) -> std::vector<std::string>
        {
            std::vector<std::string> out;
            for (std::string_view part : cg::util::split(raw, ';'))
            {
                if (!part.empty())
                {
                    out.emplace_back(part);
                }
            }
            return out;
        }

        /** AdditionalOptions 的空白切词（MSBuild 把整串按空白拆 token
         *  逐个透传到命令行尾部）。 */
        [[nodiscard]]
        auto split_whitespace(std::string_view raw) -> std::vector<std::string>
        {
            std::vector<std::string> out;
            std::istringstream       in{std::string{raw}};
            std::string              token;
            while (in >> token)
            {
                out.push_back(std::move(token));
            }
            return out;
        }

        /** 值是否目录形态（尾随路径分隔符——CL task 对目录形态的产物
         *  字段按"目录 + 源文件名 + 后缀"拼值，文件形态原样透传）。 */
        [[nodiscard]]
        auto is_dir_like(std::string_view value) -> bool
        {
            return !value.empty()
                   && (value.back() == '\\' || value.back() == '/');
        }

        /** 源文件的全名（含扩展名——产物拼值用 mod.ixx.obj / mod.ixx.ifc
         *  形态，记录通道实证）。 */
        [[nodiscard]]
        auto file_name_of(std::string_view path) -> std::string
        {
            const std::size_t slash = path.find_last_of("/\\");
            return std::string{
                slash == std::string_view::npos ? path
                                                : path.substr(slash + 1)};
        }

        /** 源文件扩展名（小写、含点；模块单元判定用）。 */
        [[nodiscard]]
        auto lower_ext_of(std::string_view path) -> std::string
        {
            const std::string name = file_name_of(path);
            const std::size_t dot = name.find_last_of('.');
            if (dot == std::string::npos || dot + 1 == name.size())
            {
                return {};
            }
            return cg::util::ascii_lower(name.substr(dot));
        }

        /** boolean metadata 的真值判定（MSBuild 布尔字面量，精确
         *  匹配——未知拼写交给未映射披露，不猜语义）。 */
        [[nodiscard]]
        auto is_true(std::string_view value) -> bool
        {
            return cg::util::ascii_iequals(value, "true");
        }

        /** 三态 boolean 的字符串归类：true / false / 空（未知拼写
         *  返回 none 形态，由调用方披露）。 */
        enum class Tri
        {
            True,
            False,
            Absent,
            Unknown
        };

        [[nodiscard]]
        auto tri_of(std::string_view value) -> Tri
        {
            if (value.empty())
            {
                return Tri::Absent;
            }
            if (is_true(value))
            {
                return Tri::True;
            }
            if (cg::util::ascii_iequals(value, "false"))
            {
                return Tri::False;
            }
            return Tri::Unknown;
        }

        /** 正形/否定形 boolean 开关追加（true → 正形，false → 否定形，
         *  空不发；否定形是否合法按记录通道实证逐字段确定）；未知拼写
         *  不代言并披露一行。 */
        void emit_tri(
            std::vector<std::string>& argv,
            const DiarySink&          sink,
            std::string_view          field_name,
            std::string_view          raw_value,
            std::string_view          positive,
            std::string_view          negative,
            Tri                       state)
        {
            switch (state)
            {
            case Tri::True:
                argv.emplace_back(positive);
                break;
            case Tri::False:
                if (!negative.empty())
                {
                    argv.emplace_back(negative);
                }
                break;
            case Tri::Absent:
                break;
            case Tri::Unknown:
                sink.note(
                    std::format(
                        "compose: field {} '{}' unmapped, skipped",
                        field_name,
                        raw_value));
                break;
            }
        }

        /** /std: 值域映射（语言标准，C++ 与 C 两张）。 */
        [[nodiscard]]
        auto cpp_std_switch(std::string_view value) -> std::string
        {
            const std::pair<std::string_view, std::string_view> map[] = {
                {"stdcpp14", "/std:c++14"},
                {"stdcpp17", "/std:c++17"},
                {"stdcpp20", "/std:c++20"},
                {"stdcpp23", "/std:c++23"},
                {"stdcpp26", "/std:c++26"},
                {"stdcpplatest", "/std:c++latest"},
            };
            for (const auto& [meta, sw] : map)
            {
                if (cg::util::ascii_iequals(value, meta))
                {
                    return std::string{sw};
                }
            }
            return {};
        }

        [[nodiscard]]
        auto c_std_switch(std::string_view value) -> std::string
        {
            const std::pair<std::string_view, std::string_view> map[] = {
                {"stdc11", "/std:c11"},
                {"stdc17", "/std:c17"},
            };
            for (const auto& [meta, sw] : map)
            {
                if (cg::util::ascii_iequals(value, meta))
                {
                    return std::string{sw};
                }
            }
            return {};
        }

        /** WarningLevel → /W 开关；空值回落属性默认档（一级警告，CL task 的
         *  ToolSwitch 默认，记录通道实证——工程未写警告级时 MSBuild
         *  实发的也是这一档）。EnableAllWarnings → /Wall。 */
        [[nodiscard]]
        auto warning_switch(std::string_view value) -> std::string
        {
            if (value.empty())
            {
                return "/W1";
            }
            if (cg::util::ascii_iequals(value, "EnableAllWarnings"))
            {
                return "/Wall";
            }
            const std::pair<std::string_view, std::string_view> map[] = {
                {"Level0", "/W0"},
                {"Level1", "/W1"},
                {"Level2", "/W2"},
                {"Level3", "/W3"},
                {"Level4", "/W4"},
            };
            for (const auto& [meta, sw] : map)
            {
                if (cg::util::ascii_iequals(value, meta))
                {
                    return std::string{sw};
                }
            }
            return {};
        }

        /** WarningLevel 档位数字（ExternalWarningLevel 继承档用）；
         *  EnableAllWarnings 记为 4（外部头警告级没有 all 档，最高档
         *  承接——推断面在注释与测试披露）。 */
        [[nodiscard]]
        auto warning_tier(std::string_view value) -> int
        {
            if (cg::util::ascii_iequals(value, "Level0"))
            {
                return 0;
            }
            if (cg::util::ascii_iequals(value, "Level1"))
            {
                return 1;
            }
            if (cg::util::ascii_iequals(value, "Level2"))
            {
                return 2;
            }
            if (cg::util::ascii_iequals(value, "Level3"))
            {
                return 3;
            }
            if (cg::util::ascii_iequals(value, "Level4")
                || cg::util::ascii_iequals(value, "EnableAllWarnings"))
            {
                return 4;
            }
            return 1; // 空值/未知：属性默认档（与 warning_switch 同源）
        }

        /** 单工程已知不进命令行的字段名（工程级披露一次，防 TU 级刷屏）。 */
        void note_known_unemitted(
            const cg::util::json::ValueView& item_definition,
            const DiarySink&                 sink)
        {
            if (!obj_str(item_definition, "ExternalIncludePath").empty())
            {
                sink.note(
                    "compose: field ExternalIncludePath not emitted "
                    "(CL task carries it only under the external-warning "
                    "pipeline; record channel shows no /external:I)");
            }
            if (const std::string v =
                    obj_str(item_definition, "ScanSourceForModuleDependencies");
                !v.empty() && !cg::util::ascii_iequals(v, "false"))
            {
                sink.note(
                    "compose: field ScanSourceForModuleDependencies not "
                    "emitted (drives the scan pass; evaluation channel has "
                    "no scan pass)");
            }
        }

    } // namespace detail

} // namespace cg::msbuild::compose
