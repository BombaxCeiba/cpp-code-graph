/**
 * @module cg.analysis.propagate.slots
 *
 * @brief 槽记录类型：类型集区段仓库、槽侧文本区、传播槽的记录、内存
 *        槽键与哈希、变量名域、槽行版本戳、多类型槽的回退原因、实参
 *        落点与出参写回边。
 *
 * @internal 只放类型与两个自由函数，不放传播流程；上下文继承链的链头
 *           与各阶段单元都从这里取槽记录类型。
 */
export module cg.analysis.propagate.slots;

import std;
import cg.util;
import cg.db.schema;
import cg.analysis.model;
import cg.analysis.snapshot;
import cg.analysis.propagate.model;

export namespace cg::analysis
{

    namespace propagate_detail
    {

        /**
         * @brief 槽类型集 arena：单一连续缓冲，每槽一个 (offset,len) 区段。
         *
         * @internal 写路径是尾追加 + 保序归并（见 run() 内 add_types）：新集落
         *           尾部新区段，旧区段成死区，由分代压缩回收（活元素 < 半仓时
         *           按槽下标序紧凑重排——区段内容不变仅位置变，一切语义只读
         *           区段内容，压缩等价）。区段只以 (off,len) 下标寻址：追加
         *           扩容（realloc）后裸指针失效而下标恒有效。
         *
         *           区段级驻留（相同集合共享同一段）：append_dedup 先查驻留
         *           表，arena 内已有内容相同的区段时直接复用其 (off,len)，
         *           不追加。非空类型集重复度高（槽终态大量同集——单元素集
         *           占比高的形态下 10 倍量级），驻留把"每槽一份区段"收敛为
         *           "每 distinct 集一份"，arena 与分代压缩后的常驻体积按重复
         *           度等比缩小；add_types 的并集结果命中已有区段时旧区段立即
         *           失效成死区、零追加。驻留表键是区段内容的哈希，条目存
         *           (off,len)——内容访问经 buf 实时进行（buf 扩容只换底层指
         *           针，off/len 键不失效）；哈希碰撞链由内容相等比较收口，
         *           相同 (off,len) 不会重复登记（每段只 emplace 一次）。一切
         *           语义只读区段内容，共享仅使多个 (off,len) 指向同一处，
         *           行为等价。
         */
        struct TypeArena
        {
            std::vector<std::int32_t> buf;
            /**
             * @brief 从快照整块拷进来的前缀长度：分代压缩只整理它后面
             *        追加的部分，前缀原样保留。
             *
             * @internal 槽记录里的初始集与上一轮结果区段都落在前缀里，前
             *           缀不动它们的引用就不用改；前缀里被剔除槽留下的死
             *           区以快照的区段数组大小为上界，写出时合成会去重。
             */
            std::size_t pinned = 0;
            /**
             * @brief 区段驻留表：区段内容的 xxh3 哈希 -> (off,len) 链。
             *
             * @internal 哈希一次算完：区段是连续的 4 字节整数，整块当作字节
             *           串喂入，种子为零。全量重建点与分代压缩同步（压缩重
             *           建后旧行全部作废）。
             */
            std::unordered_map<
                std::uint64_t,
                std::vector<std::pair<std::uint32_t, std::uint32_t>>>
                dedup;

            /** @brief 尾追加一段 id（返回新段 offset；不查驻留表）。 */
            [[nodiscard]]
            auto append(std::span<const std::int32_t> ids) -> std::uint32_t
            {
                const auto off = static_cast<std::uint32_t>(buf.size());
                buf.insert(buf.end(), ids.begin(), ids.end());
                return off;
            }

            /**
             * @brief 带驻留的追加：arena 已有内容相同的区段时复用，否则追加
             *        并登记。
             * @return (off, len)。空区间恒 (0,0)（空集视图与任何 off 等价）。
             */
            [[nodiscard]]
            auto append_dedup(std::span<const std::int32_t> ids)
                -> std::pair<std::uint32_t, std::uint32_t>
            {
                if (ids.empty())
                {
                    return {0, 0};
                }
                const std::uint64_t h =
                    cg::util::xxhash::hash64(std::as_bytes(ids));
                if (const auto it = dedup.find(h); it != dedup.end())
                {
                    for (const auto& [off, len] : it->second)
                    {
                        if (len == ids.size()
                            && std::equal(
                                buf.begin() + off,
                                buf.begin() + off + len,
                                ids.begin(),
                                ids.end()))
                        {
                            return {off, len};
                        }
                    }
                }
                const auto off = append(ids);
                dedup[h].emplace_back(
                    off,
                    static_cast<std::uint32_t>(ids.size()));
                return {off, static_cast<std::uint32_t>(ids.size())};
            }

            /**
             * @brief 把 arena 里已有的一个区段登记进驻留表（空段不登记；
             *        同一段只登记一次）。
             *
             * @internal 快照恢复的区段不是经 append_dedup 追加的，驻留表
             *           要按区段补登记，之后的并集才能复用它们。
             */
            void register_segment(std::uint32_t off, std::uint32_t len)
            {
                if (len == 0)
                {
                    return;
                }
                const std::uint64_t h =
                    cg::util::xxhash::hash64(std::as_bytes(view(off, len)));
                auto& chain = dedup[h];
                for (const auto& [o, l] : chain)
                {
                    if (o == off && l == len)
                    {
                        return;
                    }
                }
                chain.emplace_back(off, len);
            }

            /** @brief 区段视图（只读；buf 任何变更后需重取）。 */
            [[nodiscard]]
            auto view(std::uint32_t off, std::uint32_t len) const
                -> std::span<const std::int32_t>
            {
                return std::span<const std::int32_t>{
                    buf.data() + off,
                    static_cast<std::size_t>(len)};
            }
        };

        /**
         * @brief 文本区：分块追加、地址稳定的字节区（原因、关联变量、关
         *        联键等槽侧文本都住在这里）。
         *
         * @internal 快照的文本段整块拷进第一块；行流新建的槽与传播期改
         *           写的原因往后追加。块一旦分配不再搬移，先前交出去的
         *           视图全程有效；一条文本不跨块。块等大，所以一段文本
         *           有一个"虚拟偏移"（块号乘块大小加块内位置），记录里的
         *           文本引用用的就是它，装入的文本段偏移从零起、原样可用。
         */
        class TextArena
        {
        public:
            /** @brief 一块的大小（字节）；快照文本段更大时按它的大小开。 */
            static constexpr std::size_t chunk_bytes = 1U << 20;

            TextArena() { new_chunk(); }

            /** @brief 追加一段文本，返回指向它的视图。 */
            [[nodiscard]]
            auto add(std::string_view s) -> std::string_view
            {
                if (used_ + s.size() > chunk_size_)
                {
                    new_chunk();
                }
                char* const dst = chunks_.back().get() + used_;
                if (!s.empty())
                {
                    std::memcpy(dst, s.data(), s.size());
                }
                used_ += s.size();
                return {dst, s.size()};
            }

            /** @brief 整块装入一段字节（快照的文本段），成为第一块。 */
            void load(std::string_view bytes)
            {
                chunks_.clear();
                chunk_size_ = std::max(chunk_bytes, bytes.size());
                new_chunk();
                if (!bytes.empty())
                {
                    std::memcpy(
                        chunks_.back().get(),
                        bytes.data(),
                        bytes.size());
                }
                used_ = bytes.size();
            }

            /** @brief 虚拟偏移处的视图。 */
            [[nodiscard]]
            auto at(std::uint32_t off, std::uint32_t len) const
                -> std::string_view
            {
                const std::size_t k = off / chunk_size_;
                return {chunks_[k].get() + (off % chunk_size_), len};
            }

            /** @brief 本区里一段视图的虚拟偏移与长度（写出快照用）。 */
            [[nodiscard]]
            auto ref(std::string_view v) const
                -> std::pair<std::uint32_t, std::uint32_t>
            {
                for (std::size_t k = 0; k < chunks_.size(); ++k)
                {
                    const char* const base = chunks_[k].get();
                    if (v.data() >= base && v.data() < base + chunk_size_)
                    {
                        return {
                            static_cast<std::uint32_t>(
                                k * chunk_size_
                                + static_cast<std::size_t>(v.data() - base)),
                            static_cast<std::uint32_t>(v.size())};
                    }
                }
                return {0, 0};
            }

        private:
            void new_chunk()
            {
                chunks_.push_back(
                    std::make_unique_for_overwrite<char[]>(chunk_size_));
                used_ = 0;
            }

            std::vector<std::unique_ptr<char[]>> chunks_;
            std::size_t                          chunk_size_ = chunk_bytes;
            std::size_t                          used_ = 0;
        };

        struct HintSlot
        {
            /**
             * @brief 槽的完整记录：身份、初始值、上一轮结果。
             *
             * @internal 与快照文件里的记录同构；保留槽从映射平凡拷贝而
             *           来，行流新建的槽按行填。装载之后初始值只读；上一
             *           结果只在"写回比较"与"闭包外槽直接取用"两处被读，
             *           传播期从不改写其内容（分代压缩会搬动快照前缀之外
             *           的区段并随之改写位置引用；前缀里的区段原样保留）。
             */
            snap::SlotRec rec;
            /**
             * @brief 槽键整数分量：owner 规范 id（随符号投影每轮重解析）。
             * @internal 仅供内存索引（槽索引/形参表/增量种子）使用；变量
             *           名编号取 rec.var_id（字符串表里的编号，稳定）。
             */
            std::int64_t owner_id = 0;
            /** @brief 属主唯一键文本，指向符号投影行内的串（零拷贝）。 */
            std::string_view owner_key;
            /** @brief 变量名文本，指向 var 域登记表的键（节点不搬移，整轮
             *          有效）。 */
            std::string_view var_name;
            /** @brief 关联变量与关联键文本，指向文本区。 */
            std::string_view related_var;
            std::string_view related_key;
            /**
             * @brief 本槽带上一轮结果（保留槽恒真；行流新建的槽只有对
             *        应一条被剔除记录时为真）。
             * @internal 增量覆盖检查用它：非脏槽没有上一轮结果就不可重
             *           建，整体降级全量。
             */
            bool has_warm = false;
            /**
             * @brief 本轮类型集区段：类型集 arena 的 (offset,len)。
             * @internal 区段内容是有序去重的类型编号（编号是类型键文本在
             *           字符串表里的编号，按入库先后分配、稳定不变；区段
             *           按编号升序——排序、去重与集合并归并都在编号上进
             *           行；"留字典序名次靠前的"截断与对外的文本输出顺序
             *           靠本轮类型表的名次，见 cg.analysis.typeorder。空类
             *           型串的编号 0 保留：批内空串参与计数与截断名额，写
             *           入侧跳过）。闭包内槽从初始值起算，闭包外槽从上一
             *           轮结果起算。
             */
            std::uint32_t type_off = 0;
            std::uint32_t type_len = 0;
            Confidence    confidence = Confidence::Fallback;
            HintSource    source = HintSource::Declared;
            /** @brief 本轮原因（文本区视图；改写等于追加新文本再改指向）。 */
            std::string_view reason;
            /**
             * @brief 槽级类型集截断观测（MAX_TYPES）。
             * @internal 三要素——定义：本槽类型集写入时被 MAX_TYPES 截断
             *           （函数内别名拷贝与实参→形参传播两处 resize 点置位），
             *           或经拷贝路径从已标记源槽传染；
             *           soundness 边界：只置位不复位，标记是过近似——被截断
             *           丢弃的类型可能已由其它路径补齐时仍标记（宁可多报不
             *           完整、不漏报）；fallback 清单：独立 bool，绝不写进
             *           reason（final 阶段会被 multiple_reason 整串覆盖），
             *           经 PropagatedHint 与 PropagatedSite 的截断位透出，
             *           由 dispatch 主路径追加
             *           ";slot_type_truncated" 后缀（非空才加分号）。
             */
            bool truncated_here = false;

            /** @brief 槽带 OutParamFlow 行（取址实参回填的行存在性门槛；
             *           定义与消费方见 rec.init_flags 的说明）。 */
            [[nodiscard]]
            auto has_outparam_flow() const noexcept -> bool
            {
                return (rec.init_flags & snap::init_flags::has_outparam_flow)
                       != 0;
            }

            /** @brief 置位 OutParamFlow 行标记。 */
            void set_outparam_flow() noexcept
            {
                rec.init_flags |= snap::init_flags::has_outparam_flow;
            }

            /** @brief 槽带派生闭包种子行（out_param_this 与 iid 锁两形态）。 */
            [[nodiscard]]
            auto derived_seed() const noexcept -> bool
            {
                return (rec.init_flags & snap::init_flags::derived_seed) != 0;
            }

            /** @brief 置位派生种子标记。 */
            void set_derived_seed() noexcept
            {
                rec.init_flags |= snap::init_flags::derived_seed;
            }
        };

        /**
         * @brief 槽在内存里的键：owner 规范符号行号 × 变量名编号。
         *
         * @internal owner 分量取 unique_key 的规范 id（同键多符号按首见收
         *           敛），槽装载侧用行内 owner_id 直接规范化、查询侧按键串
         *           解析——两侧落到同一规范 id 当且仅当唯一键文本相等；var
         *           分量是变量名在字符串表里的编号（槽装载期随行登记，外
         *           加 "#ret" 预热与形参 "#p{n}" 注册），var 域封闭后查询
         *           miss 即无槽，与字符串 find miss 同义。热路径（装载去重
         *           / 槽索引 / 形参查找 / 别名解析）的键构造与比较全部整数
         *           化，消掉每次的字符串拼接分配与第二次字符串哈希。
         */
        struct SlotKey
        {
            std::int64_t  owner = 0;
            cg::db::StrId var = 0;
            bool          operator==(const SlotKey& other) const = default;
        };

        /**
         * @brief SlotKey 的哈希：属主的符号行号与变量名编号经 pair_hash
         *        混合（两个小整数只混合一次不够，见 pair_hash 的说明）。
         *
         * 调用运算符在 GCC 编译器下不承诺不抛出，原因见
         * cg::util::is_gcc。
         */
        struct SlotKeyHash
        {
            [[nodiscard]]
            auto operator()(const SlotKey& key) const
                noexcept(!cg::util::is_gcc) -> std::size_t
            {
                return cg::util::pair_hash(
                    static_cast<std::size_t>(key.owner),
                    static_cast<std::size_t>(key.var));
            }
        };

        /**
         * @brief var 域：变量名文本到字符串表编号。槽装载期封闭（"#ret"
         *        预热与形参 "#p{n}" 注册在外），之后只查不增。
         */
        using VarDomain = cg::util::StringMap<cg::db::StrId>;

        /** @brief 槽行版本戳（定义见 cg::analysis::analysis_slots_ver）。 */
        inline constexpr int SLOT_VER = analysis_slots_ver;

        /**
         * @brief 多类型槽的 fallback 原因：按类型集来源区分，不一律写成
         *        param_flow_multiple。
         */
        [[nodiscard]]
        inline auto multiple_reason(
            HintSource         source,
            const std::string& original) -> std::string
        {
            switch (source)
            {
            case HintSource::ParamFlow:
                // 多类型实参流吞掉槽 reason 里的族扇投后缀时补回——
                // 类型构成里有扇投来源（;param_flow_family）是披露面信息，
                // 与多类型措辞并存（出参族词根经下方 default 分支天然保
                // 留，此处对齐）。
                return original.find("param_flow_family") != std::string::npos
                           ? "param_flow_multiple;param_flow_family"
                           : "param_flow_multiple";
            case HintSource::FieldFlow:
                return "field_flow_multiple";
            case HintSource::ReturnFlow:
                return "return_flow_multiple";
            case HintSource::LocalCopy:
                return "local_copy_multiple";
            case HintSource::DirectAggregate:
                // 条件表达式合流是 DirectAggregate 的多类型来源。
                return "conditional_merge";
            default:
                break;
            }
            if (original.empty())
            {
                return "multiple_dynamic_types";
            }
            return std::format("{}_multiple", original);
        }

        /**
         * @brief 实参预解析的“无槽”哨兵值（ArgFlow 三个落点字段用）。
         */
        constexpr std::size_t NPOS = static_cast<std::size_t>(-1);

        /**
         * @brief 站点单个实参的静态预解析结果（preresolve_edges 填充）。
         *
         * @internal 槽/站点集合在传播期不变，实参的三个落点（形参槽/实参
         *           变量槽/项目内调用的返回槽）各解析一次（全扫版每轮重复
         *           解析的成本消解）。
         */
        struct ArgFlow
        {
            std::uint32_t arg = 0;
            std::size_t   target = NPOS;   // 形参槽（无则 NPOS）
            std::size_t   arg_slot = NPOS; // 实参变量槽
            std::size_t   ret_slot = NPOS; // 实参 = 项目内调用时的返回槽
            /**
             * @brief 虚族扇投的族内目标槽（直连槽不存在时沿 overrides
             *        边取族内每个有体 override 的同位置形参槽）。
             * @internal 直连命中的站点不填（接收者已可唯一时并集只稀释
             *           决议唯一性）；空 = 不扇投（非虚调用/全库无该形参
             *           位/族内无有体成员）。批源（arg_slot/ret_slot/直收
             *           批）与直连共享，投递语义见不动点 kA 段。
             */
            std::vector<std::uint32_t> family_targets;
        };

        /**
         * @brief 站点的一条出参写回边（被调形参槽 -> 调用方实参槽）。
         *
         * @internal family=true 为虚族并集边：直连槽无写回行时沿 overrides
         *           族取同位置槽的回退（回传档位 Low、reason
         *           =out_param_family，与直连边的 Medium/out_param_flow
         *           在披露层可区分）。
         */
        struct WbEdge
        {
            std::uint32_t param = 0;
            std::uint32_t dst = 0;
            bool          family = false;
        };
    } // namespace propagate_detail

} // namespace cg::analysis
