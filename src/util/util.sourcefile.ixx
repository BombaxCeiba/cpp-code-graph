/**
 * @module cg.util.sourcefile
 *
 * @brief ASCII 大小写折叠与源文件扩展名分类。
 *
 * @internal
 * 从 cg.util 拆出来的底层单元：cg.util.msvcswitch 判"分写开关后面是不是
 * 值"时要问"下一个 token 是不是翻译单元输入"，而 cg.util 再导出
 * msvcswitch，两者不能互相导入，所以这张表下沉到这里，cg.util 再导出
 * 保持 `cg::util::classify_source_path` 等名字不变。只依赖 `import std;`。
 */
export module cg.util.sourcefile;

import std;

export namespace cg::util
{
    /**
     * @brief ASCII 大小写折叠：'A'-'Z' 映射为小写，其余字节原样。
     *
     * 折叠口径跨环境确定（路径与扩展名比较的既定要求）：仓内无人调用
     * setlocale，进程 locale 恒为 "C"，std::tolower 在该 locale 下恰好只
     * 折叠 'A'-'Z'、其余字节原样。仓内 ASCII 折叠的唯一定义（替换昔日
     * 路径折叠、方言 flag 折叠、db 文件路径匹配各自的手写版本）。
     */
    /** @brief ascii_lower 的单字符形态：逐字符比较处的折叠单点。 */
    [[nodiscard]]
    inline auto ascii_lower_char(char c) -> char
    {
        return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }

    [[nodiscard]]
    inline auto ascii_lower(std::string_view text) -> std::string
    {
        std::string out;
        out.reserve(text.size());
        for (const char c : text)
        {
            out.push_back(ascii_lower_char(c));
        }
        return out;
    }

    /**
     * @brief C/C++ 源文件扩展名的分类（单一事实源）。
     *
     * 既往五张分散的扩展名表（compile_db×2、translate、pipeline、钩子）
     * 大小写语义不一，且钩子处大写 .CPP 静默漏判。本枚举把全仓用到的
     * 源扩展名切成语义类，各消费点以"类的具名子集"表达自己的集合（见
     * cg.util 的 is_* 谓词），扩展名拼写与折叠规则只此一处。
     *
     * @internal 与 is_project_file 同先例：按 ASCII 折叠后缀判定（风险
     * 不对称——漏判 .CPP 意味着整条管线对它失明，多收一个文件的代价由
     * 各消费点自己的下游判定吸收）。
     */
    enum class SourceFileClass : std::uint8_t
    {
        None,          ///< 非源文件（配置/文档/脚本等）
        CSource,       ///< .c——C 翻译单元
        CppSource,     ///< .cpp/.cxx/.cc/.c++——C++ 翻译单元
        ModuleUnit,    ///< .cppm/.cxxm/.ixx/.mpp/.mxx/.c++m——模块单元
        Header,        ///< .h/.hh/.hpp/.hxx/.inl——常规头文件
        ForcedInclude, ///< .inc——强制包含体（Unity 拼接块）
        ComGenerated,  ///< .tlh/.tli——MSVC COM 类型库生成头
    };

    /**
     * @brief 按折叠后缀把路径归类到源文件类；非源扩展给 None。
     *
     * 输入可以是完整路径或裸 token（PCH 旗标值等）：判定只看折叠后的
     * 尾段。
     */
    [[nodiscard]]
    inline auto classify_source_path(std::string_view path) -> SourceFileClass
    {
        const std::string lower = ascii_lower(path);
        struct Entry
        {
            std::string_view ext;
            SourceFileClass  cls;
        };
        static constexpr Entry TABLE[] = {
            {".cpp", SourceFileClass::CppSource},
            {".cxx", SourceFileClass::CppSource},
            {".cc", SourceFileClass::CppSource},
            {".c++", SourceFileClass::CppSource},
            {".c", SourceFileClass::CSource},
            {".cppm", SourceFileClass::ModuleUnit},
            {".cxxm", SourceFileClass::ModuleUnit},
            {".ixx", SourceFileClass::ModuleUnit},
            {".mpp", SourceFileClass::ModuleUnit},
            {".mxx", SourceFileClass::ModuleUnit},
            {".c++m", SourceFileClass::ModuleUnit},
            {".h", SourceFileClass::Header},
            {".hh", SourceFileClass::Header},
            {".hpp", SourceFileClass::Header},
            {".hxx", SourceFileClass::Header},
            {".inl", SourceFileClass::Header},
            {".inc", SourceFileClass::ForcedInclude},
            {".tlh", SourceFileClass::ComGenerated},
            {".tli", SourceFileClass::ComGenerated},
        };
        for (const Entry& e : TABLE)
        {
            if (lower.size() >= e.ext.size()
                && lower.compare(
                       lower.size() - e.ext.size(),
                       e.ext.size(),
                       e.ext)
                       == 0)
            {
                return e.cls;
            }
        }
        return SourceFileClass::None;
    }

    /**
     * @brief 翻译单元输入扩展（cl 分写旗标值的"源文件不是值"判定）。
     *
     * 子集 = CSource ∪ CppSource ∪ ModuleUnit。消费点：cg.util.msvcswitch
     * 的值判定（compile_db 装载、msbuild 适配器、PCH 重放剥离都经它）。
     */
    [[nodiscard]]
    inline auto is_tu_input_file(std::string_view path) -> bool
    {
        using C = SourceFileClass;
        switch (classify_source_path(path))
        {
        case C::CSource:
        case C::CppSource:
        case C::ModuleUnit:
            return true;
        default:
            return false;
        }
    }

} // namespace cg::util
