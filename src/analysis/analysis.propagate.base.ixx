/**
 * @module cg.analysis.propagate.base
 *
 * @brief 类型集传播上下文继承链的链头：类 RunCtxBase 放上下文的全部数据
 *        成员、嵌套类型、构造函数，以及被多个阶段共用的小函数。
 *
 * @internal 各阶段单元继承本单元或更上层的单元；对外只有
 *           cg.analysis.propagate 里的 run，RunCtxBase 与各层类名只在
 *           本单元家族内部使用。
 */
export module cg.analysis.propagate.base;

import std;
import cg.util;
import cg.db.schema;
import cg.db.typeset;
import cg.db.store;
import cg.db.query.stats;
import cg.analysis.model;
import cg.analysis.snapshot;
import cg.analysis.typeorder;
import cg.analysis.propagate.model;
import cg.analysis.propagate.symbits;
import cg.analysis.propagate.slots;
import cg.analysis.propagate.symbollookup;

export namespace cg::analysis
{

    namespace propagate_detail
    {

        /**
         * @brief run() 的共享上下文的链头：装载/闭包/不动点/终态各段的全部
         *        中间态（数据成员与嵌套类型）、构造函数，以及被多个阶段共用
         *        的小函数。
         *
         * @internal 巨型函数拆分的函数群载体——run() 只保留段序编排与分段计
         *           时聚合，各段按既有段落注释边界提为成员函数（成员名与拆
         *           分前的局部变量同名，段体逐字搬迁）。段序与计时打点位置
         *           和拆分前一致：六个装载子段之和恒等于 load_us。数据成员的
         *           声明顺序与拆分前一致。
         */
        struct RunCtxBase
        {
            /**
             * @brief 槽的族并集静态裁剪面的每槽状态：惰性构建标记、是否
             *        裁剪、允许面位图（语义见成员 slot_family_clip 的说明）。
             */
            struct FamilyClip
            {
                bool    init = false; // 惰性构建标记
                bool    clip = false; // false = 不裁（无静态面/解析失败）
                SymBits allowed{};
            };

            /**
             * @brief 族并集批类型对实参槽静态面的判定三态（面惰性构建）。
             *
             * @internal 两类不可解析的处置方向相反：静态面类型解析失败
             *           = 证明界立不起来，整体不裁（保守保持 may）；批类型
             *           解析失败 = 决议端同样解析不了它（id_of_key miss 计
             *           absent、家族距离无从参与），进槽只会阻断收敛——
             *           直接不投递（它不构成任何可消费的证据）。allowed
             *           面构建一次全批共用。面外（kClipped）与面内
             *           （kAllowed）分开回报：全批面外时消费方的对称守卫
             *           整体不裁（闭包残缺形态下真实现整批判界外，零投
             *           递会饿死唯一决议——宁漏勿饿）。
             */
            enum class FamilyFace : std::uint8_t
            {
                kUnresolvable, // 键不在符号域：决议端无法消费
                kAllowed,      // 面内（或面未立）：投递
                kClipped,      // 面外：裁剪（全批面外时由守卫回捞）
            };

            /**
             * @brief 传播四阶段的队列位面：实参→形参（arg_param）、
             *        入参反传族并集扇投（param_fanout）、写回
             *        （writeback）、返回值→调用点（return_flow）。
             */
            enum class Phase : std::uint8_t
            {
                kArgParam,
                kParamFanout,
                kWriteback,
                kReturnFlow
            };

            /**
             * @brief 不动点的四阶段队列位面：每个阶段一张"本轮待处理"与
             *        一张"下一轮待处理"（槽位面与槽下标对齐，站点位面与
             *        站点下标对齐）。
             */
            struct DueQueues
            {
                std::vector<char> arg_param_due, arg_param_next;
                std::vector<char> param_fanout_due, param_fanout_next;
                std::vector<char> writeback_due, writeback_next;
                std::vector<char> return_flow_due, return_flow_next;
            };

            // ---- 输入与结果 ----
            /** @brief 当前连接（同一事务内可见本批已写入的行）。 */
            cg::db::GraphStore& store;
            /** @brief 类型 oracle 接缝。 */
            const TypeOracle& oracle;
            /** @brief 预载符号投影（owned_rows 归 run 持有，此处只借针）。 */
            const std::vector<cg::db::IndexRow>* shared_rows;
            /** @brief 增量计划（nullptr/active=false = 全量路径）。 */
            IncrementalPlan* plan;
            /** @brief 符号域分层解析索引。 */
            const SymbolLookup& lookup;
            /** @brief 结果累积器（run 终态移出返回）。 */
            PropagationState out;

            // ---- 装载行集与增量输入 ----
            /** @brief hints 行（快照路径=脏文件重读集，否则全表）。 */
            std::vector<cg::db::TypeHintRow> hint_rows;
            /** @brief call_sites 行（列裁剪投影；终态移入 out.source_sites）。
             */
            std::vector<cg::db::CallSiteRow> site_rows;
            /** @brief 增量脏文件集（非增量批为空）。 */
            std::unordered_set<cg::db::FileId> dirty_fids;
            /** @brief 本批是否增量候选（plan 非空且 active）。 */
            bool incr_candidate = false;
            /** @brief 槽有线索行位于脏文件（与 slots 下标对齐）。 */
            std::vector<char> slot_row_dirty;

            // ---- QI this 派生闭包与符号规范域 ----
            /** @brief extends 下行邻接（首个派生行触发惰性装载）。 */
            std::optional<
                std::unordered_map<std::int64_t, std::vector<std::int64_t>>>
                extends_down;
            /** @brief 根 -> 后代闭包位图的缓存。 */
            std::unordered_map<std::int64_t, SymBits> derived_bits_of;
            /**
             * @brief overrides 边双向邻接（键值均已规范化到符号规范 id）。
             *
             * @internal 首个虚族查询触发惰性装载（语料无虚装填站点时零成
             *           本）；装载时把边端符号 id 换算成规范 id，与 param_of
             *           的槽键域一致（同键多符号的边端直查会假 miss 漏成
             *           员）。边端键悬空（符号已删）跳过——宁漏勿错。
             */
            std::optional<std::pair<
                std::unordered_map<std::int64_t, std::vector<std::int64_t>>,
                std::unordered_map<std::int64_t, std::vector<std::int64_t>>>>
                overrides_adj;
            /** @brief 方法规范 id -> 覆盖族成员规范 id（含自身；记忆化）。 */
            std::unordered_map<std::int64_t, std::vector<std::int64_t>>
                virtual_family_of;
            /**
             * @brief (方法规范 id × 形参域 id) -> 族内同位置形参槽下标。
             *
             * @internal 只收录有体成员的同位置槽（槽存在即有体——形参数
             *           据行只在函数体采集时发射）；成员自己的写回行不再是
             *           门槛：转发出参形态（体内把指针转发给工厂函数、无
             *           `*pp=` 直写行）的实现类同样要向族并集贡献其槽终态
             *           （转发链的证据已在该槽内，may 并集语义不区分证据
             *           的获取路径）。空集也缓存（miss 与空族的重复查询零
             *           成本）。
             */
            std::unordered_map<SlotKey, std::vector<std::uint32_t>, SlotKeyHash>
                virtual_family_params_of;
            /**
             * @brief (方法规范 id × 形参域 id) -> 族内有体成员的同位置形
             *        参槽下标。
             *
             * @internal 与 virtual_family_params_of 的门槛差异：只要求槽存在
             *           （形参数据行只在函数体采集时发射，槽存在即有
             *           体），不带写回行门槛——入参扇投要的是能把实参证
             *           据投进去的每个有体实现，无论该实现是否写穿出参。
             *           空集也缓存（miss 与空族的重复查询零成本）。
             */
            std::unordered_map<SlotKey, std::vector<std::uint32_t>, SlotKeyHash>
                virtual_family_body_params_of;
            /** @brief 虚族并集写回边计数（观测面，run 终态转 out）。 */
            std::size_t family_wb_edges = 0;
            /** @brief 虚族扇投入参边计数（观测面，run 终态转 out）。 */
            std::size_t family_pf_edges = 0;
            /** @brief 实收族写回槽数（终态物化段累加，run 终态转 out）。 */
            std::size_t family_wb_fed_slots = 0;
            /** @brief 实收扇投槽数（终态物化段累加，run 终态转 out）。 */
            std::size_t family_pf_fed_slots = 0;
            /**
             * @brief 槽的族并集静态裁剪面（与 slots 对齐）。
             *
             * @internal allowed = 槽静态声明类型自身 ∪ 各类型的 extends
             *           后代闭包（含 specializes 特化折算，见
             *           derived_closure_bits）。QI/GetBase 类巨族的 may
             *           并集注入静态类型已可证的具体类出参（如 QI 快速
             *           路径的 T** 出参）会把静态可证的唯一决议稀释成巨
             *           族披露——族边投递前按此面裁剪；接口静态面（后代
             *           = 全部实现类）天然不裁，虚族救活主场景零损失。
             *           裁剪只收紧可证界外（宁漏方向），静态面任一非模
             *           板类型解析失败即整体不裁；模板记录（出参壳的主
             *           模板）不是语义类型面——其语义面是模板实参 T（采
             *           集侧已把壳 pointee 实参键追加进静态面），壳键跳
             *           过、由实参键立界，剥壳后为空的纯壳面整体不裁。
             *           闭包残缺（缺边形态）时真实现会被整批判界外——
             *           面外裁剪配有对称守卫（见 family_clip_batch），
             *           全批面外的槽整体不裁，宁可漏投不饿死真决议。
             */
            std::vector<FamilyClip> slot_family_clip;
            /** @brief 族边裁剪过滤的复用缓冲（热路径免逐边分配）：面内
             *        类型落这里。 */
            std::vector<std::int32_t> family_clip_scratch;
            /** @brief 族边裁剪过滤的复用缓冲：面外类型落这里（全批面外
             *        且有守卫时整体放行）。 */
            std::vector<std::int32_t> family_offface_scratch;
            /** @brief 虚族扇投的稳定批缓冲（批指向 arena 时先拷到这里，
             *        投递引起的 arena 扩容不会让它悬空）。 */
            std::vector<std::int32_t> fanout_batch;
            /**
             * @brief 槽收到过族并集投递的标记（与 slots 对齐）。
             *
             * @internal 槽标签遵循"最高档来源"语义（add_types 同档/低档不
             *           改写），族边把类型并进被更高档标签占位的槽时来源
             *           不可见——终态物化对被投递槽的 reason 追加
             *           out_param_family 后缀，披露层据此区分族并集救活
             *           面（类型构成事实与标签档位解耦）。
             */
            std::vector<char> slot_family_fed;
            /**
             * @brief 槽收到过入参族扇投的标记（与 slots 对齐）。
             *
             * @internal 与 slot_family_fed（出参族写回）分记：两个方向
             *           的族边都以 Low 档并入，槽标签遵循最高档来源语义
             *           时扇投来源不可见——终态物化对被扇投槽的 reason
             *           追加 param_flow_family 后缀，披露层据此区分入参
             *           扇投救活面。
             */
            std::vector<char> slot_family_pf_fed;
            /** @brief unique_key -> 规范符号 id（键指向 shared_rows 行内串）。
             */
            cg::util::StringViewMap<std::int64_t> key_to_canon;
            /** @brief 任意符号 id -> 同键规范 id（同键多符号首见收敛）。 */
            std::unordered_map<std::int64_t, std::int64_t> canon_of_id;
            /** @brief 唯一键的字符串表编号 -> 规范符号 id（类型编号与槽的
             *           属主编号都是唯一键编号，按编号直查免取文本）。 */
            std::unordered_map<cg::db::StrId, std::int64_t> canon_of_key_id;

            // ---- 快照恢复（读侧）与 var 域 ----
            /** @brief 映射成功的快照（nullopt = miss/未尝试；装载段结束
             *        即销毁）。 */
            std::optional<snap::SnapshotImage> snap;
            /** @brief 重建脏文件集：快照指纹对称差 ∪ 调用方脏文件集（仅
             *        快照命中时填；保留判定与重读集都读它）。 */
            std::unordered_set<cg::db::FileId> rebuild_dirty;
            /** @brief var 域登记表（变量名文本到字符串表编号；槽装载期封
             *        闭，"#ret" 预热）。 */
            VarDomain var_of;
            /** @brief 返回槽名 "#ret" 的 var 域 id。 */
            cg::db::StrId ret_var_id = 0;

            // ---- 槽域装载态 ----
            /** @brief 传播槽（owner×var 唯一，行流合并）。 */
            std::vector<HintSlot> slots;
            /** @brief 槽类型集 arena（区段语义与分代压缩见 TypeArena）。 */
            TypeArena arena;
            /** @brief 装载期字符串类型集暂存（oracle 在字符串形态上跑）。 */
            std::vector<std::vector<std::string>> pending_types;
            /**
             * @brief 转型声称缓冲（与 slots 下标对齐）。
             * @internal CastTarget 行的类型串只入缓冲不进 pending——声称绝
             *           不参与传播（不建边、不流动），传播终态槽动态集为空
             *           时才整批填入（finalize_hints），有更强证据的槽不受
             *           影响。快照保留槽的行流跳过对声称行豁免（闭包卷入
             *           复位重算后缓冲须有注入源），行集由装载侧补装。
             */
            std::vector<std::vector<std::string>> slot_cast_claims;
            /** @brief 声称根 -> 物化声称面（派生闭包串集）的装载期缓存。 */
            cg::util::StringMap<std::vector<std::string>> claim_face_of;
            /** @brief 装载期行级别名引用（槽下标, related_var 文本视图）。 */
            std::vector<std::pair<std::size_t, std::string_view>>
                pending_row_alias;
            /** @brief 槽侧文本区（原因、关联变量、关联键、变量名之外的
             *        文本都在这里；快照文本段整块装入）。 */
            TextArena text;
            /** @brief 合成快照用的区段驻留（装载收尾起、收尾止，两步合成
             *        共用；初始集与终态集都经它去重）。 */
            TypeArena compose_arena;
            /** @brief 合成快照用的文本段与去重表。 */
            std::string compose_text;
            cg::util::StringMap<std::pair<std::uint32_t, std::uint32_t>>
                compose_text_refs;
            /**
             * @brief 合成快照用的遍历次序：第 k 项是文件里第 k 条记录对
             *        应的槽在内存里的下标。
             *
             * @internal 槽在内存里的下标带着装载历史的痕迹（恢复时先装
             *           保留槽、重建槽接在后面），不把它带进文件：两次合成
             *           与行级别名边都按这一次序走，记录、区段、文本、扁平
             *           数组在文件里的布局只由内容决定，同一批终态怎么装
             *           进内存都写出同一份字节。次序规则见
             *           snapshot_record_less。
             */
            std::vector<std::uint32_t> compose_order;
            /** @brief 静态类型编号的扁平数组（记录里放区段引用；快照段
             *        整块装入，行流新建的槽往后追加）。 */
            std::vector<cg::db::TypeId> statics_flat;
            /** @brief 槽源文件编号的扁平数组（同上）。 */
            std::vector<cg::db::FileId> files_flat;
            /** @brief 行流收集的源文件引用（槽下标, 文件号）：行流结束后
             *        按槽归并进 files_flat，给行流新建的槽填区段引用。 */
            std::vector<std::pair<std::uint32_t, cg::db::FileId>> file_refs;
            /** @brief 行流收集的静态类型引用（槽下标, 类型编号），同上。 */
            std::vector<std::pair<std::uint32_t, cg::db::TypeId>> static_refs;
            /** @brief 槽键 -> 槽下标（装载去重）。 */
            std::unordered_map<SlotKey, std::size_t, SlotKeyHash> slot_of;
            /** @brief 快照保留槽的个数（它们是 slots 的前缀；行流命中保
             *        留槽时跳过，防边重复登记）。 */
            std::size_t snap_retained = 0;
            /**
             * @brief 被剔除的快照记录：槽的稳定编号 -> 记录下标。
             *
             * @internal 行流重建出同一编号的槽时，从这里把记录的上一轮
             *           结果采纳进新槽并抹掉条目；装载结束时还留在这里的
             *           就是消失的槽，收尾时交给写回删除。
             */
            std::
                unordered_map<cg::db::SlotId, std::uint32_t, cg::db::SlotIdHash>
                    dropped_by_id;

            // ---- 站点域与槽索引 ----
            /** @brief 传播站点（装载装配 + 终态填充动态类型）。 */
            std::vector<PropagatedSite> sites;
            /** @brief 站点行位于脏文件（与 sites 下标对齐）。 */
            std::vector<char> site_row_dirty;
            /** @brief 行内旧被调用者键（翻转见证，callee_key 无 FK 存活）。
             */
            std::vector<std::string> site_row_callee_key;
            /** @brief 形参槽索引：owner 规范 id × "#p{n}" -> 槽下标。 */
            std::unordered_map<SlotKey, std::size_t, SlotKeyHash> param_of;
            /** @brief 形参序号 -> "#p{n}" 的变量名编号（与 param_of
             * 同步注册）。 */
            std::unordered_map<int, cg::db::StrId> param_var_of;
            /** @brief 槽键 -> 槽下标（主索引）。 */
            std::unordered_map<SlotKey, std::size_t, SlotKeyHash> slot_index;
            /** @brief add_types 的归并暂存（arena
             * 外稳定缓冲，跨投递复用容量）。 */
            std::vector<std::int32_t> merge_scratch;

            // ---- warm 装载与类型表 ----
            /** @brief 上次提交段槽终态的行集（驻留与整表读两条来源），键
             *        是槽的稳定编号。 */
            const cg::db::SlotRowMap* warm = nullptr;
            /** @brief 本轮类型表：类型编号与类型键文本的对照，外加截断用
             *        的字典序名次（装载段收尾时 seal）。 */
            typeorder::TypeOrder type_table;
            /** @brief 每站点每实参的类型编号集（仅已解析站点参与传播）。 */
            std::vector<std::vector<std::vector<cg::db::TypeId>>> arg_ids;

            // ---- 传播边静态预解析 ----
            /** @brief 每站点的实参落点表（target/arg_slot/ret_slot）。 */
            std::vector<std::vector<ArgFlow>> site_args;
            /** @brief 每站点的出参写回边（直连边 + 虚族并集边）。 */
            std::vector<std::vector<WbEdge>> site_wb;
            /** @brief 槽 -> 函数内依赖扇出（别名/行级边的下游槽）。 */
            std::vector<std::vector<std::uint32_t>> l1_deps;
            /** @brief 槽 -> 以它为实参源的站点（实参→形参扇出）。 */
            std::vector<std::vector<std::uint32_t>> a_src_sites;
            /** @brief 形参槽 ->
             * 喂它的站点（出参写回扇出；增量时兼复位再供料）。 */
            std::vector<std::vector<std::uint32_t>> b_param_sites;
            /** @brief 返回槽 -> 消费它的槽（返回值→调用点扇出）。 */
            std::vector<std::vector<std::uint32_t>> c_consumers;
            /** @brief 增量专用：形参槽 -> 喂它的站点（仅候选时填充）。 */
            std::vector<std::vector<std::uint32_t>> a_target_sites;
            /** @brief owner 键 -> 槽下标列表（翻档旧目标定位；仅候选时填充）。
             */
            cg::util::StringMap<std::vector<std::uint32_t>> slots_of_owner;
            /** @brief 槽 -> 槽级别名源槽（单值，装载序第一条）。 */
            std::vector<std::optional<std::size_t>> l1_src_of;
            /** @brief 槽 -> 返回消费源槽（单值）。 */
            std::vector<std::optional<std::size_t>> c_src_of;
            /** @brief 槽 -> 行级多源边源列表（写回/壳字段写行）。 */
            std::vector<std::vector<std::uint32_t>> row_alias_of;
            /** @brief 槽 -> 行级死边见证 rel（解析失败的 related_var）。 */
            std::vector<std::string_view> row_alias_dead_rel;

            // ---- 增量闭包与不动点 ----
            /** @brief 槽在脏闭包内（增量重算面；finalize 与掩码消费）。 */
            std::vector<char> slot_in_closure;
            /** @brief 站点 due（闭包内待处理；类 A/类 B 见种子段注释）。 */
            std::vector<char> site_due;
            /** @brief 增量种子判定的三个集合：被删符号的唯一键、被删站点
             *        的旧被调用者键、被删行涉及的旧槽（内存键形态）。 */
            cg::util::StringViewSet                  seed_doomed_keys;
            cg::util::StringViewSet                  seed_prev_callees;
            std::unordered_set<SlotKey, SlotKeyHash> prev_slot_set;
            /** @brief 站点是否属于"输入变了、要展开目标"的一类（与站点
             *        下标对齐；另一类只处理不展开）。 */
            std::vector<char> site_propagates;
            /** @brief 脏闭包广度优先搜索的队列（条目：是不是站点，下标）
             *        与已访问计数。 */
            std::vector<std::pair<bool, std::size_t>> closure_bfs;
            std::size_t                               closure_visited = 0;
            /** @brief 增量是否成立（闭包构建后定；finalize 与 site_affected
             * 消费）。 */
            bool incr_applied = false;

            // ---- 分段计时打点（run 聚合；六装载段之和恒等于 load_us）----
            std::chrono::steady_clock::time_point t_symbols;
            std::chrono::steady_clock::time_point t_hints;
            std::chrono::steady_clock::time_point t_sites;
            std::chrono::steady_clock::time_point t_slotidx;
            std::chrono::steady_clock::time_point t_warm;
            std::chrono::steady_clock::time_point t_load1;
            std::chrono::steady_clock::time_point t_final0;

            /** @brief 不动点的队列位面（init_due_queues 清零）。 */
            DueQueues due;

            explicit RunCtxBase(
                cg::db::GraphStore&                  s,
                const TypeOracle&                    o,
                const std::vector<cg::db::IndexRow>* rows,
                IncrementalPlan*                     p,
                const SymbolLookup&                  l)
                : store{s}, oracle{o}, shared_rows{rows}, plan{p}, lookup{l}
            {
            }

            /** @brief 静态类型编号区段（记录里的引用经本函数取视图）。 */
            [[nodiscard]]
            auto static_ids_of(const HintSlot& slot) const
                -> std::span<const cg::db::TypeId>
            {
                return std::span<const cg::db::TypeId>{
                    statics_flat.data() + slot.rec.statics_off,
                    slot.rec.statics_len};
            }

            /** @brief 槽源文件编号区段（记录里的引用经本函数取视图）。 */
            [[nodiscard]]
            auto files_of(const HintSlot& slot) const
                -> std::span<const cg::db::FileId>
            {
                return std::span<const cg::db::FileId>{
                    files_flat.data() + slot.rec.files_off,
                    slot.rec.files_len};
            }

            /** @brief 槽 i 是不是快照保留槽。 */
            [[nodiscard]]
            auto from_snap(std::size_t i) const noexcept -> bool
            {
                return i < snap_retained;
            }

            /** @brief unique_key -> 规范符号 id（miss 返回 nullopt）。 */
            [[nodiscard]]
            std::optional<std::int64_t> canon_of_key(std::string_view key)
            {
                const auto it = key_to_canon.find(key);
                if (it == key_to_canon.end())
                {
                    return std::nullopt;
                }
                return it->second;
            }

            /**
             * @brief var 域登记（名已在域里时恒等返回；否则取它在字符串表
             *        里的编号并登记进域）。
             */
            [[nodiscard]]
            cg::db::StrId intern_var(std::string_view name)
            {
                if (const auto it = var_of.find(name); it != var_of.end())
                {
                    return it->second;
                }
                const cg::db::StrId id = store.intern(name);
                var_of.emplace(std::string{name}, id);
                return id;
            }

            /** @brief owner×var 的槽查找（var 域封闭，miss 即无槽）。 */
            [[nodiscard]]
            std::optional<std::size_t> find_slot(
                std::string_view owner,
                std::string_view var);

            /** @brief 槽的稳定编号：写库、写快照、查上一轮结果的键。 */
            [[nodiscard]]
            static auto slot_id_of(const HintSlot& slot) -> cg::db::SlotId
            {
                return {slot.rec.owner_id, slot.rec.var_id};
            }

            /** @brief 源槽的稳定编号：源槽下标有值就是那个槽的编号，没有
             *        下标就是全 0（没有源）。 */
            [[nodiscard]]
            auto slot_id_of(const std::optional<std::size_t>& src) const
                -> cg::db::SlotId
            {
                return src.has_value() ? slot_id_of(slots[*src])
                                       : cg::db::SlotId{};
            }

            /** @brief 槽键的整数形态（内存索引键；集合命中判定用）。 */
            [[nodiscard]]
            static auto slot_key_of(const HintSlot& slot) -> SlotKey
            {
                return {slot.owner_id, slot.rec.var_id};
            }
        };

        inline std::optional<std::size_t> RunCtxBase::find_slot(
            std::string_view owner,
            std::string_view var)
        {
            // owner 规范化 + var 域查找（var 域已封闭：miss 即无槽，与
            // 字符串键 find miss 同义；owner 键串不在符号域 =
            // 无槽以此为宿主）。
            const auto oid = canon_of_key(owner);
            const auto vit = var_of.find(var);
            if (!oid.has_value() || vit == var_of.end())
            {
                return std::nullopt;
            }
            const auto it = slot_index.find(SlotKey{*oid, vit->second});
            if (it == slot_index.end())
            {
                return std::nullopt;
            }
            return it->second;
        }
    } // namespace propagate_detail

} // namespace cg::analysis
