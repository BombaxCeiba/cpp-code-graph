/**
 * @module cg.analysis.snapshot
 *
 * @brief 类型传播槽侧状态的紧凑完整转储：提交后原子落盘，下一进程映射
 *        文件、整体校验一遍哈希后直接装载，替代线索表与槽终态表的全表
 *        读。
 *
 * @internal 文件形态：定长头部（魔数、格式版本、端序标记、总字节数、七
 *           个计数）+ 程序身份串 + 段目录（八条的偏移与字节数）+ 七个数
 *           据段（16 字节对齐）+ 一个空的保留段。段：文本（原因、关联变
 *           量、关联键、终态原因、行级别名的对方变量名、指纹的命令摘要
 *           的原样字节，写侧去重）、槽记录（144 字节定长，就是内存里槽
 *           记录的前半部分）、类型集区段（32 位整数，初始集与终态集共
 *           用）、静态类型编号、源文件编号、行级别名、指纹基线。整数数
 *           组原样存取；记录里的区段引用与文本引用在装载时原样可用，装
 *           载只做整块拷贝与必要的指针修正。
 *
 *           身份与失效：快照路径 = `<db_path>`.snap。库里记着文件整体
 *           的哈希与字节数（元数据键 analysis_snapshot_hash 与
 *           analysis_snap_bytes，与写回同一事务写入）；哈希是带种子
 *           的 xxh3，种子取自当前程序的身份串（应用版本、格式版本、槽
 *           行版本、库结构版本与布局自述相接），不从文件里读任何值来算。
 *           读侧顺序：库里没有哈希键就不开文件；开了先做几项整数比较的
 *           浅查（身份串不等即刻否决），再把整个文件算一遍哈希，对上才
 *           用。它同时管住"是不是该用的那一份、内容有没有坏、格式是不是
 *           当前版本"。快照只是加速器：随时可以删，删了走全表读，结果不
 *           变。
 *
 *           槽身份存稳定编号（字符串表里的编号）：属主编号是唯一键的
 *           编号，变量名编号同理；文本一律不在快照里（属主键取自符号投
 *           影，变量名按编号批量取），只有库里没有编号的文本留原样字节。
 *
 *           只发布 64 位程序；恢复资格由调用方按库路径是不是文件库判
 *           定。
 */

module;
#include <cstddef> // offsetof 是宏，import std 不透传宏，须在全局模块片段引入

export module cg.analysis.snapshot;

import std;
import cg.util;
import cg.util.platform;
import cg.util.xxhash;
import cg.db.schema;

export namespace cg::analysis::snap
{

    /** @brief 快照格式版本（头部 fmt_ver；布局或语义变更时递增，失配即弃）。 */
    inline constexpr std::uint32_t format_version = 4;

    /** @brief 头部的魔数。 */
    inline constexpr std::string_view magic = "CCGSNAP4";

    /** @brief 槽记录的定长字节数（文件内与内存里同构）。 */
    inline constexpr std::size_t slot_record_bytes = 144;

    /** @brief 程序身份串在文件头里占的字节数（零结尾、零填充）。 */
    inline constexpr std::size_t identity_bytes = 96;

    /** @brief 槽记录初始态标志位。 */
    namespace init_flags
    {
        /** @brief 槽带 OutParamFlow 行（取址实参回填的行存在性门槛）。 */
        inline constexpr std::uint32_t has_outparam_flow = 1U;
        /** @brief 槽带 out_param_this 或 iid 锁一类的派生行。 */
        inline constexpr std::uint32_t derived_seed = 2U;
    } // namespace init_flags

    /** @brief 槽记录上一轮结果的标志位。 */
    namespace warm_flags
    {
        /** @brief 上一轮终态带槽级截断标记。 */
        inline constexpr std::uint32_t truncated = 1U;
    } // namespace warm_flags

    /**
     * @brief 槽的完整记录：身份、初始值、上一轮结果；文件记录与内存里
     *        槽记录的前半部分是同一个结构，平凡可拷贝。
     *
     * @internal 区段引用 (off, len) 指向类型集区段数组；文本引用指向文
     *           本段；静态类型与源文件引用指向各自的扁平数组。全部是
     *           4 字节或 8 字节字段，无对齐洞。上一轮结果只读：传播期
     *           改写的是槽的另外一组"本轮值"，写出时才合成为新的上一轮
     *           结果。别名源与返回源是槽的稳定编号，全 0 表示没有。
     */
    struct SlotRec
    {
        // ---- 身份 ----
        cg::db::StrId owner_id = 0;
        cg::db::StrId var_id = 0;
        // ---- 初始值 ----
        std::uint32_t init_off = 0;
        std::uint32_t init_len = 0;
        std::int32_t  init_conf = 0;
        std::int32_t  init_src = 0;
        std::uint32_t reason_off = 0;
        std::uint32_t reason_len = 0;
        std::uint32_t relvar_off = 0;
        std::uint32_t relvar_len = 0;
        std::uint32_t relkey_off = 0;
        std::uint32_t relkey_len = 0;
        std::int32_t  param_index = -1;
        std::uint32_t init_flags = 0;
        std::uint32_t statics_off = 0;
        std::uint32_t statics_len = 0;
        std::uint32_t files_off = 0;
        std::uint32_t files_len = 0;
        // ---- 上一轮结果 ----
        std::uint32_t warm_off = 0;
        std::uint32_t warm_len = 0;
        std::int32_t  warm_conf = 0;
        std::int32_t  warm_src = 0;
        std::uint32_t wreason_off = 0;
        std::uint32_t wreason_len = 0;
        std::uint32_t warm_flags = 0;
        std::uint32_t reserved = 0;
        cg::db::StrId alias_owner = 0;
        cg::db::StrId alias_var = 0;
        cg::db::StrId ret_owner = 0;
        cg::db::StrId ret_var = 0;

        /** @brief 别名源的稳定编号（全 0 表示没有）。 */
        [[nodiscard]]
        constexpr auto alias_id() const noexcept -> cg::db::SlotId
        {
            return {alias_owner, alias_var};
        }

        /** @brief 返回源的稳定编号（全 0 表示没有）。 */
        [[nodiscard]]
        constexpr auto ret_id() const noexcept -> cg::db::SlotId
        {
            return {ret_owner, ret_var};
        }
    };
    static_assert(sizeof(SlotRec) == slot_record_bytes);
    static_assert(std::is_trivially_copyable_v<SlotRec>);
    static_assert(std::has_unique_object_representations_v<SlotRec>);

    /** @brief 行级别名边：槽下标与对方变量名的文本引用。 */
    struct RowAliasRec
    {
        std::uint32_t slot = 0;
        std::uint32_t rel_off = 0;
        std::uint32_t rel_len = 0;
    };
    static_assert(sizeof(RowAliasRec) == 12);
    static_assert(std::is_trivially_copyable_v<RowAliasRec>);
    static_assert(std::has_unique_object_representations_v<RowAliasRec>);

    /**
     * @brief 指纹基线一条：文件编号加命令摘要文本引用（空摘要长度为零，无填
     *        充字节）。
     */
    struct FingerprintRec
    {
        std::int64_t  file_id = 0;
        std::uint32_t digest_off = 0;
        std::uint32_t digest_len = 0;
    };
    static_assert(sizeof(FingerprintRec) == 16);
    static_assert(std::is_trivially_copyable_v<FingerprintRec>);
    static_assert(std::has_unique_object_representations_v<FingerprintRec>);

    /**
     * @brief 一份快照的合成产物（写侧装配；读侧不物化成它）。
     *
     * @internal 以整数数组为主，文本是一段字符串（text；fingerprints 里
     *           的命令摘要也是串）：槽记录按下标对齐，区段引用指向
     *           arena，文本引用指向 text。
     */
    struct SnapshotData
    {
        std::vector<SlotRec>                slots;
        std::vector<std::int32_t>           arena;
        std::string                         text;
        std::vector<std::int32_t>           statics;
        std::vector<std::int64_t>           files;
        std::vector<RowAliasRec>            row_alias;
        std::vector<cg::db::FingerprintRow> fingerprints;
    };

    namespace detail
    {

        /** @brief 头部（80 字节；小端）。 */
        struct HeaderPod
        {
            char          magic[8];
            std::uint32_t fmt_ver;
            std::uint32_t endian_marker;
            std::uint64_t total_bytes;
            std::uint64_t slot_count;
            std::uint64_t arena_count;
            std::uint64_t statics_count;
            std::uint64_t files_count;
            std::uint64_t row_alias_count;
            std::uint64_t fp_count;
            std::uint64_t text_bytes;
        };
        static_assert(sizeof(HeaderPod) == 80);
        static_assert(std::is_trivially_copyable_v<HeaderPod>);
        static_assert(std::has_unique_object_representations_v<HeaderPod>);

        /** @brief 段目录条目（24 字节）。 */
        struct SegEntryPod
        {
            std::uint32_t kind;
            std::uint32_t reserved;
            std::uint64_t offset;
            std::uint64_t bytes;
        };
        static_assert(sizeof(SegEntryPod) == 24);
        static_assert(std::is_trivially_copyable_v<SegEntryPod>);
        static_assert(std::has_unique_object_representations_v<SegEntryPod>);

        /** @brief 段的个数（目录条数）：文本、槽记录、区段、静态类型、
         *        源文件、行级别名、指纹、保留。 */
        inline constexpr std::size_t segment_count = 8;
        inline constexpr std::size_t directory_bytes =
            sizeof(HeaderPod) + identity_bytes
            + segment_count * sizeof(SegEntryPod);

        /** @brief 把若干布局数值拼成身份串里的布局自述（64 位）。 */
        [[nodiscard]]
        inline auto layout_digest() -> std::uint64_t
        {
            const std::array<std::uint64_t, 33> words{
                sizeof(SlotRec),
                offsetof(SlotRec, owner_id),
                offsetof(SlotRec, var_id),
                offsetof(SlotRec, init_off),
                offsetof(SlotRec, init_len),
                offsetof(SlotRec, init_conf),
                offsetof(SlotRec, init_src),
                offsetof(SlotRec, reason_off),
                offsetof(SlotRec, reason_len),
                offsetof(SlotRec, relvar_off),
                offsetof(SlotRec, relvar_len),
                offsetof(SlotRec, relkey_off),
                offsetof(SlotRec, relkey_len),
                offsetof(SlotRec, param_index),
                offsetof(SlotRec, init_flags),
                offsetof(SlotRec, statics_off),
                offsetof(SlotRec, statics_len),
                offsetof(SlotRec, files_off),
                offsetof(SlotRec, files_len),
                offsetof(SlotRec, warm_off),
                offsetof(SlotRec, warm_len),
                offsetof(SlotRec, warm_conf),
                offsetof(SlotRec, warm_src),
                offsetof(SlotRec, wreason_off),
                offsetof(SlotRec, wreason_len),
                offsetof(SlotRec, warm_flags),
                offsetof(SlotRec, alias_owner),
                offsetof(SlotRec, ret_var),
                sizeof(HeaderPod),
                sizeof(FingerprintRec),
                offsetof(FingerprintRec, file_id),
                offsetof(FingerprintRec, digest_off),
                offsetof(FingerprintRec, digest_len),
            };
            return cg::util::xxhash::hash64(std::as_bytes(std::span{words}));
        }

        /** @brief 把长度向上对齐到 16 的倍数。 */
        [[nodiscard]]
        constexpr auto align16(std::uint64_t n) noexcept -> std::uint64_t
        {
            return (n + 15U) & ~std::uint64_t{15U};
        }

        /** @brief 区段引用 (off, len) 是否整个落在长度为 size 的数组里。 */
        [[nodiscard]]
        constexpr auto within(
            std::uint32_t off,
            std::uint32_t len,
            std::uint64_t size) noexcept -> bool
        {
            return static_cast<std::uint64_t>(off) + len <= size;
        }

        /** @brief 段长是否装得下 need 字节（条数乘每条字节数）。 */
        [[nodiscard]]
        constexpr auto holds(
            std::uint64_t seg_bytes,
            std::uint64_t need) noexcept -> bool
        {
            return seg_bytes >= need;
        }

        /**
         * @brief 写侧自检：每条记录的引用都在各自数组的界内，编号都为
         *        正，类型编号非负。
         *
         * @internal 哈希只回答"文件字节与写出时一致"，不回答"写出时的结
         *           构合法"；这里就是写侧的深查，不过按序列化失败处理。
         */
        [[nodiscard]]
        inline auto structure_ok(const SnapshotData& d) -> bool
        {
            for (const SlotRec& s : d.slots)
            {
                if (s.owner_id <= 0 || s.var_id <= 0)
                {
                    return false;
                }
                if (!within(s.init_off, s.init_len, d.arena.size())
                    || !within(s.warm_off, s.warm_len, d.arena.size())
                    || !within(s.statics_off, s.statics_len, d.statics.size())
                    || !within(s.files_off, s.files_len, d.files.size()))
                {
                    return false;
                }
                if (!within(s.reason_off, s.reason_len, d.text.size())
                    || !within(s.relvar_off, s.relvar_len, d.text.size())
                    || !within(s.relkey_off, s.relkey_len, d.text.size())
                    || !within(s.wreason_off, s.wreason_len, d.text.size()))
                {
                    return false;
                }
                for (const cg::db::SlotId src : {s.alias_id(), s.ret_id()})
                {
                    const bool none = src.owner == 0 && src.var == 0;
                    const bool some = src.owner > 0 && src.var > 0;
                    if (!none && !some)
                    {
                        return false;
                    }
                }
            }
            for (const std::int32_t v : d.arena)
            {
                if (v < 0)
                {
                    return false;
                }
            }
            for (const std::int32_t v : d.statics)
            {
                if (v < 0)
                {
                    return false;
                }
            }
            for (const RowAliasRec& a : d.row_alias)
            {
                if (a.slot >= d.slots.size()
                    || !within(a.rel_off, a.rel_len, d.text.size()))
                {
                    return false;
                }
            }
            return true;
        }

    } // namespace detail

    /**
     * @brief 当前程序的身份串：应用版本、格式版本、槽行版本、库结构版
     *        本与布局自述以竖线相接。
     *
     * @internal 布局自述从真实的结构定义算出，记录的尺寸或字段位置一变
     *           身份串就变；字段换含义、比较规则变这类自述看不见的事，
     *           仍要递增格式版本或槽行版本。身份串的哈希是文件哈希的种
     *           子，所以程序一变旧快照必然对不上。
     */
    [[nodiscard]]
    inline auto program_identity(std::uint32_t slots_ver) -> std::string
    {
        return std::format(
            "{}|{}|{}|{}|{:016x}",
            cg::util::version,
            format_version,
            slots_ver,
            cg::db::schema_version,
            detail::layout_digest());
    }

    /** @brief 身份串派生的哈希种子（身份串本身的 xxh3，种子为零）。 */
    [[nodiscard]]
    inline auto identity_seed(std::string_view identity) -> std::uint64_t
    {
        return cg::util::xxhash::hash64(identity);
    }

    /**
     * @brief 文件整体哈希：带种子的 xxh3 一次算完，种子取自身份串。
     *
     * @internal 读侧传入的身份串必须是当前程序自己的，不能从文件里读
     *           出来再算——否则新程序会把旧程序写的、字节没变的文件算
     *           出同一个哈希而接受它。
     */
    [[nodiscard]]
    inline auto file_hash(
        std::span<const std::byte> bytes,
        std::string_view           identity) -> std::uint64_t
    {
        return cg::util::xxhash::hash64_seeded(bytes, identity_seed(identity));
    }

    /**
     * @brief 序列化一份快照：头部、身份串、段目录、七个数据段。
     *
     * @param identity 当前程序的身份串（写进文件头供人看与快速否决）。
     * @return 完整文件字节；空串表示数据自身不健全（引用越界、编号非
     *         正、类型编号为负），调用方按"快照不可写"处理并清除库里
     *         的哈希键。
     */
    [[nodiscard]]
    inline auto serialize(const SnapshotData& data, std::string_view identity)
        -> std::string
    {
        if (!detail::structure_ok(data) || identity.size() >= identity_bytes)
        {
            return {};
        }
        using detail::SegEntryPod;
        detail::HeaderPod header{};
        std::memcpy(header.magic, magic.data(), magic.size());
        header.fmt_ver = format_version;
        header.endian_marker = 0x01020304U;
        header.slot_count = data.slots.size();
        header.arena_count = data.arena.size();
        header.statics_count = data.statics.size();
        header.files_count = data.files.size();
        header.row_alias_count = data.row_alias.size();
        header.fp_count = data.fingerprints.size();

        // 文本登记器：指纹的命令摘要也要进文本段。去重表的键是文本视图，
        // 必须指向调用期间一直活着的串（data.fingerprints 里的摘要本身）；
        // 指向临时串的键在临时串销毁后成了悬空视图，查重会时灵时不灵。
        cg::util::StringViewMap<std::pair<std::uint32_t, std::uint32_t>>
                                    digest_ref;
        std::string                 text = data.text;
        std::vector<FingerprintRec> fps;
        fps.reserve(data.fingerprints.size());
        for (const cg::db::FingerprintRow& fp : data.fingerprints)
        {
            std::pair<std::uint32_t, std::uint32_t> ref{0, 0};
            if (!fp.cmd_digest.empty())
            {
                if (const auto it = digest_ref.find(fp.cmd_digest);
                    it != digest_ref.end())
                {
                    ref = it->second;
                }
                else
                {
                    ref = {
                        static_cast<std::uint32_t>(text.size()),
                        static_cast<std::uint32_t>(fp.cmd_digest.size())};
                    text.append(fp.cmd_digest);
                    digest_ref.emplace(std::string_view{fp.cmd_digest}, ref);
                }
            }
            fps.push_back(
                FingerprintRec{
                    .file_id = fp.file_id,
                    .digest_off = ref.first,
                    .digest_len = ref.second});
        }
        header.text_bytes = text.size();

        struct Segment
        {
            const void* data;
            std::size_t bytes;
        };
        const std::array<Segment, detail::segment_count> segments{{
            {text.data(), text.size()},
            {data.slots.data(), data.slots.size() * sizeof(SlotRec)},
            {data.arena.data(), data.arena.size() * 4},
            {data.statics.data(), data.statics.size() * 4},
            {data.files.data(), data.files.size() * 8},
            {data.row_alias.data(),
             data.row_alias.size() * sizeof(RowAliasRec)},
            {fps.data(), fps.size() * sizeof(FingerprintRec)},
            {nullptr, 0},
        }};
        std::array<SegEntryPod, detail::segment_count>   entries{};
        std::uint64_t cursor = detail::directory_bytes;
        for (std::size_t i = 0; i < detail::segment_count; ++i)
        {
            entries[i].kind = static_cast<std::uint32_t>(i + 1);
            entries[i].offset = cursor;
            entries[i].bytes = segments[i].bytes;
            cursor = detail::align16(cursor + segments[i].bytes);
        }
        header.total_bytes = cursor;

        std::string out;
        out.reserve(static_cast<std::size_t>(cursor));
        out.append(reinterpret_cast<const char*>(&header), sizeof(header));
        char identity_field[identity_bytes]{};
        std::memcpy(identity_field, identity.data(), identity.size());
        out.append(identity_field, identity_bytes);
        out.append(
            reinterpret_cast<const char*>(entries.data()),
            entries.size() * sizeof(SegEntryPod));
        for (const Segment& seg : segments)
        {
            if (seg.bytes == 0)
            {
                continue;
            }
            out.append(static_cast<const char*>(seg.data), seg.bytes);
            out.append(
                static_cast<std::size_t>(detail::align16(out.size()))
                    - out.size(),
                '\0');
        }
        return out;
    }

    /**
     * @brief 恢复请求：路径 + 库里记着的哈希与字节数（调用方在装载前读）。
     */
    struct RestoreRequest
    {
        std::filesystem::path path;
        std::uint64_t         expected_hash = 0;
        std::uint64_t         expected_bytes = 0;
    };

    /**
     * @brief 映射成功的快照：只读视图包，句柄与视图由本类持有。
     *
     * @internal 活到装载段结束：全部需要的数据拷进堆数组后即销毁，之后
     *           写新快照时映射必然已解除。
     */
    class SnapshotImage
    {
    public:
        SnapshotImage() = default;

        /**
         * @brief 建立映射并校验：浅查、整体哈希、指纹键对称差。
         *
         * @internal 任何一步失败都返回空的可选对象并把原因写进 miss_reason
         *           （哈希通过之前不读任何一条记录）；返回的对象映射必然
         *           有效。
         */
        [[nodiscard]]
        static auto open(
            const RestoreRequest&                   req,
            std::uint32_t                           slots_ver,
            std::span<const cg::db::FingerprintRow> fingerprints_now,
            std::string& miss_reason) -> std::optional<SnapshotImage>;

        /** @brief 槽记录（只读）。 */
        [[nodiscard]]
        auto slots() const noexcept -> std::span<const SlotRec>
        {
            return slots_;
        }

        /** @brief 类型集区段（只读）。 */
        [[nodiscard]]
        auto arena() const noexcept -> std::span<const std::int32_t>
        {
            return arena_;
        }

        /** @brief 静态类型编号（只读）。 */
        [[nodiscard]]
        auto statics() const noexcept -> std::span<const std::int32_t>
        {
            return statics_;
        }

        /** @brief 源文件编号（只读）。 */
        [[nodiscard]]
        auto files() const noexcept -> std::span<const std::int64_t>
        {
            return files_;
        }

        /** @brief 一条槽记录引用的源文件编号区段（只读）。 */
        [[nodiscard]]
        auto files_of(const SlotRec& rec) const noexcept
            -> std::span<const std::int64_t>
        {
            return files_.subspan(rec.files_off, rec.files_len);
        }

        /** @brief 行级别名边（只读）。 */
        [[nodiscard]]
        auto row_alias() const noexcept -> std::span<const RowAliasRec>
        {
            return row_alias_;
        }

        /** @brief 文本段（只读字节）。 */
        [[nodiscard]]
        auto text() const noexcept -> std::string_view
        {
            return text_;
        }

        /**
         * @brief 指纹键对称差报出的脏文件（只比文件编号与命令摘要构成的键
         *        是否在集合中，作为调用方脏文件集之外的补充）。
         */
        [[nodiscard]]
        auto dirty_files() const noexcept
            -> const std::unordered_set<cg::db::FileId>&
        {
            return dirty_files_;
        }

    private:
        /** @brief 记下原因并返回"没有映像"。 */
        [[nodiscard]]
        static auto reject(std::string& miss_reason, std::string_view why)
            -> std::optional<SnapshotImage>
        {
            miss_reason.assign(why);
            return std::nullopt;
        }

        /** @brief 映射字节里的第 idx 段（目录已核对过界）。 */
        [[nodiscard]]
        auto segment(std::size_t idx) const noexcept
            -> std::span<const std::byte>
        {
            const detail::SegEntryPod& e = entries_[idx];
            return {
                bytes_.data() + e.offset,
                static_cast<std::size_t>(e.bytes)};
        }

        cg::util::platform::ReadOnlyMap    map_;
        std::span<const std::byte>         bytes_;
        const detail::SegEntryPod*         entries_ = nullptr;
        std::span<const SlotRec>           slots_;
        std::span<const std::int32_t>      arena_;
        std::span<const std::int32_t>      statics_;
        std::span<const std::int64_t>      files_;
        std::span<const RowAliasRec>       row_alias_;
        std::string_view                   text_;
        std::unordered_set<cg::db::FileId> dirty_files_;
    };

    [[nodiscard]]
    inline auto SnapshotImage::open(
        const RestoreRequest&                   req,
        std::uint32_t                           slots_ver,
        std::span<const cg::db::FingerprintRow> fingerprints_now,
        std::string& miss_reason) -> std::optional<SnapshotImage>
    {
        using detail::HeaderPod;
        using detail::SegEntryPod;

        miss_reason.clear();
        const std::string identity = program_identity(slots_ver);
        SnapshotImage     image;
        image.map_ = cg::util::platform::ReadOnlyMap{req.path};
        if (!image.map_.valid())
        {
            return reject(miss_reason, "open");
        }
        image.bytes_ = image.map_.bytes();
        const std::span<const std::byte>& bytes = image.bytes_;
        if (bytes.size() != req.expected_bytes
            || bytes.size() < detail::directory_bytes)
        {
            return reject(miss_reason, "size");
        }
        const auto* head = reinterpret_cast<const HeaderPod*>(bytes.data());
        if (std::memcmp(head->magic, magic.data(), magic.size()) != 0)
        {
            const std::string_view got_magic{head->magic, magic.size()};
            if (got_magic == "CCGSNAP1" || got_magic == "CCGSNAP2"
                || got_magic == "CCGSNAP3")
            {
                // 旧格式：魔数不同，按版本不符报。
                return reject(miss_reason, "fmt-ver");
            }
            return reject(miss_reason, "magic");
        }
        if (head->endian_marker != 0x01020304U)
        {
            return reject(miss_reason, "endian");
        }
        if (head->fmt_ver != format_version)
        {
            return reject(miss_reason, "fmt-ver");
        }
        if (head->total_bytes != bytes.size())
        {
            return reject(miss_reason, "size");
        }
        // 身份串：文件里的副本只用来快速否决，判定依据是哈希。
        const std::string_view file_identity{
            reinterpret_cast<const char*>(bytes.data() + sizeof(HeaderPod)),
            identity_bytes};
        const auto             id_end = file_identity.find('\0');
        const std::string_view trimmed = id_end == std::string_view::npos
                                             ? file_identity
                                             : file_identity.substr(0, id_end);
        if (trimmed != identity)
        {
            return reject(miss_reason, "identity");
        }
        // 段目录：八条，种类按序，偏移对齐、在界内、首尾相接。
        image.entries_ = reinterpret_cast<const SegEntryPod*>(
            bytes.data() + sizeof(HeaderPod) + identity_bytes);
        const SegEntryPod* entries = image.entries_;
        std::uint64_t      cursor = detail::directory_bytes;
        for (std::size_t i = 0; i < detail::segment_count; ++i)
        {
            const SegEntryPod& e = entries[i];
            if (e.kind != i + 1 || e.offset != cursor)
            {
                return reject(miss_reason, "seg-dir");
            }
            if (e.bytes > bytes.size() || e.offset > bytes.size() - e.bytes)
            {
                return reject(miss_reason, "seg-dir");
            }
            cursor = detail::align16(e.offset + e.bytes);
        }
        if (cursor != bytes.size())
        {
            return reject(miss_reason, "seg-dir");
        }
        // 整体哈希：种子取自当前程序的身份串。
        if (file_hash(bytes, identity) != req.expected_hash)
        {
            return reject(miss_reason, "hash");
        }
        // 计数与段长：条数乘每条字节数不超过段长。先于一切按条数读记录
        // 的步骤（下面的指纹基线循环）。
        if (!detail::holds(
                entries[1].bytes,
                head->slot_count * slot_record_bytes)
            || !detail::holds(entries[2].bytes, head->arena_count * 4)
            || !detail::holds(entries[3].bytes, head->statics_count * 4)
            || !detail::holds(entries[4].bytes, head->files_count * 8)
            || !detail::holds(
                entries[5].bytes,
                head->row_alias_count * sizeof(RowAliasRec))
            || !detail::holds(
                entries[6].bytes,
                head->fp_count * sizeof(FingerprintRec))
            || entries[0].bytes != head->text_bytes)
        {
            return reject(miss_reason, "counts");
        }
        // 指纹键对称差（只比文件编号与命令摘要构成的键是否在集合中）→ 补充
        // 脏文件集（有序连续数组归并，避免红黑树节点逐条堆分配）。
        using FpKey = std::pair<cg::db::FileId, std::string_view>;
        std::vector<FpKey> fp_now;
        fp_now.reserve(fingerprints_now.size());
        for (const cg::db::FingerprintRow& fp : fingerprints_now)
        {
            fp_now.emplace_back(fp.file_id, std::string_view{fp.cmd_digest});
        }
        std::ranges::sort(fp_now);
        const auto [now_dup_begin, now_dup_end] = std::ranges::unique(fp_now);
        fp_now.erase(now_dup_begin, now_dup_end);

        const std::span<const std::byte> text_bytes = image.segment(0);
        const std::string_view           text{
            reinterpret_cast<const char*>(text_bytes.data()),
            text_bytes.size()};
        image.text_ = text;
        const auto* fp_recs =
            reinterpret_cast<const FingerprintRec*>(image.segment(6).data());
        std::vector<FpKey> fp_base;
        fp_base.reserve(static_cast<std::size_t>(head->fp_count));
        for (std::size_t i = 0; i < head->fp_count; ++i)
        {
            const FingerprintRec& rec = fp_recs[i];
            fp_base.emplace_back(
                rec.file_id,
                text.substr(rec.digest_off, rec.digest_len));
        }
        std::ranges::sort(fp_base);
        if (std::ranges::adjacent_find(fp_base) != fp_base.end())
        {
            return reject(miss_reason, "fp-dup");
        }
        std::size_t base_i = 0;
        std::size_t now_i = 0;
        while (base_i < fp_base.size() && now_i < fp_now.size())
        {
            if (fp_base[base_i] < fp_now[now_i])
            {
                image.dirty_files_.insert(fp_base[base_i++].first);
            }
            else if (fp_now[now_i] < fp_base[base_i])
            {
                image.dirty_files_.insert(fp_now[now_i++].first);
            }
            else
            {
                ++base_i;
                ++now_i;
            }
        }
        while (base_i < fp_base.size())
        {
            image.dirty_files_.insert(fp_base[base_i++].first);
        }
        while (now_i < fp_now.size())
        {
            image.dirty_files_.insert(fp_now[now_i++].first);
        }
        image.slots_ = {
            reinterpret_cast<const SlotRec*>(image.segment(1).data()),
            static_cast<std::size_t>(head->slot_count)};
        image.arena_ = {
            reinterpret_cast<const std::int32_t*>(image.segment(2).data()),
            static_cast<std::size_t>(head->arena_count)};
        image.statics_ = {
            reinterpret_cast<const std::int32_t*>(image.segment(3).data()),
            static_cast<std::size_t>(head->statics_count)};
        image.files_ = {
            reinterpret_cast<const std::int64_t*>(image.segment(4).data()),
            static_cast<std::size_t>(head->files_count)};
        image.row_alias_ = {
            reinterpret_cast<const RowAliasRec*>(image.segment(5).data()),
            static_cast<std::size_t>(head->row_alias_count)};
        return image;
    }

    /**
     * @brief 快照路径约定：`<db_path>`.snap（与库同目录同基名，多配置库与
     *        多库并存天然隔离）。
     */
    [[nodiscard]]
    inline auto snapshot_path(const std::string& db_path)
        -> std::filesystem::path
    {
        std::filesystem::path p{db_path};
        p += ".snap";
        return p;
    }

    /**
     * @brief 清扫快照旁边遗留的临时文件：提交之后、改名之前崩溃留下的
     *        `<快照路径>.<十二位十六进制>.tmp`。
     *
     * @internal 只删修改时间早于一小时的那个形态，正在写的临时文件不
     *           会这么老；目录打不开、单个文件删不掉都静默（清扫只是
     *           收残，不是正确性的一部分）。
     */
    inline void sweep_temp_files(const std::filesystem::path& snap_path)
    {
        namespace fs = std::filesystem;
        std::error_code          ec;
        const fs::path           dir = snap_path.parent_path();
        const std::string        stem = snap_path.filename().string() + ".";
        const fs::file_time_type cutoff =
            fs::file_time_type::clock::now() - std::chrono::hours(1);
        fs::directory_iterator it{
            dir,
            fs::directory_options::skip_permission_denied,
            ec};
        for (fs::directory_iterator end; !ec && it != end; it.increment(ec))
        {
            const std::string name = it->path().filename().string();
            if (!name.starts_with(stem) || !name.ends_with(".tmp"))
            {
                continue;
            }
            std::error_code ec2;
            if (it->last_write_time(ec2) < cutoff)
            {
                (void)fs::remove(it->path(), ec2);
            }
        }
    }

} // namespace cg::analysis::snap
