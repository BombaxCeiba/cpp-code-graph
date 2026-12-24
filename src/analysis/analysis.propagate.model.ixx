/**
 * @module cg.analysis.propagate.model
 *
 * @brief 类型集传播的对外数据模型：传播后的线索槽与调用点、一次传播
 *        的状态与分段计时、增量计划、槽终态表的版本号、站点的五桶
 *        分类。
 *
 * @internal 模型类型与常量都在 cg::analysis 命名空间里；传播本体的
 *           各单元（cg.analysis.propagate.*）与派发单元都从这里取
 *           这些名字。
 */
export module cg.analysis.propagate.model;

import std;
import cg.db.schema;
import cg.db.typeset;
import cg.analysis.model;
import cg.analysis.snapshot;

export namespace cg::analysis
{

    /**
     * @brief 传播后的一个线索槽。
     *
     * @internal owner_key、var_name、types 三个文本字段是对外形态（调用
     *           点表仍是文本，按文本查槽；types 按文本字典序排好）；id 与
     *           type_ids 是落库形态（稳定编号；type_ids 按编号升序）。
     */
    struct PropagatedHint
    {
        std::string owner_key;
        std::string var_name;
        /** @brief 槽的稳定编号：属主唯一键的编号加变量名的编号。 */
        cg::db::SlotId           id;
        std::vector<std::string> types;
        /** @brief 类型编号数组（升序、去重），槽终态表类型集列的原样。 */
        std::vector<cg::db::TypeId> type_ids;
        std::vector<std::string>    static_types;
        Confidence                  confidence = Confidence::Fallback;
        HintSource                  source = HintSource::Declared;
        std::string                 reason;
        /** @brief 槽级截断观测的透出（三要素定义见
         *         propagate_detail::HintSlot::truncated_here）。 */
        bool truncated_here = false;
        /**
         * @brief 本次运行解析出的函数内别名源槽（全 0 表示没有别名边）。
         * @internal 落 analysis_slots 的两个源槽编号列：下一轮增量据此
         *           检测"源槽漂移/消失"（删除传播的见证）。
         */
        cg::db::SlotId alias_src;
        /** @brief 同上，返回值传播源槽（analysis_slots 的另两个编号列）。 */
        cg::db::SlotId ret_src;
        /**
         * @brief 本槽终态是否为增量 warm 原值直通（未进脏闭包重算）。
         * @internal 写回侧消费契约：true 时 type_ids/confidence/source/
         *           reason/truncated/alias_src/ret_src 各列与 analysis_slots
         *           既有行恒等，写回可跳过逐列比对直接免写。
         *           恒等论证：前五列由 warm 回填直拷（type_ids 是上一轮
         *           落库的编号数组原样，写回时编码出的字节块与库里的
         *           字节块逐字节相同）；alias_src/ret_src 由增量种子段的
         *           漂移检查背书（源槽编号漂移恒种子进闭包，闭包外必与
         *           warm 行相等）。全量路径恒 false，行为不变。
         */
        bool from_warm = false;
        /**
         * @brief 本槽终态与上一轮结果逐列相等（写回可跳过逐列比对）。
         * @internal 比较在收尾做：本轮值的类型集编号数组、置信度、来源、
         *           原因、截断标记、别名源、返回源与槽记录里的上一轮结果
         *           逐列比。驻留与整表读两条路径的上一轮结果装载时也进
         *           了记录，所以三种来源同一处比较。没有上一轮结果的槽
         *           恒为假。
         */
        bool unchanged = false;
    };

    /** @brief 传播后的一个调用点。 */
    struct PropagatedSite
    {
        std::int64_t site_id = 0;
        std::string  caller_key;
        /** @brief 调用者所属记录（`this->field` 接收者的槽所有者）。 */
        std::string caller_owner_key;
        bool        is_virtual = false;
        bool        qualified = false;
        bool        indirect = false;
        std::string receiver_name;
        /**
         * @brief 接收者形态位（双态，与 CallSiteRec 同义）：name 非空 =
         *        经 `this->field` 取出；name 空 + 位 true = 接收者表达式
         *        在场但采集层未解析（决议端隐式 this 回退见位即不接管）。
         */
        bool                                  receiver_is_this = false;
        std::string                           receiver_owner_key;
        std::string                           file;
        std::int64_t                          file_id = 0;
        int                                   line = 0;
        std::vector<std::string>              static_types;
        std::vector<std::string>              dynamic_types;
        std::vector<std::vector<std::string>> arg_types;
        std::vector<std::string>              arg_vars;
        std::vector<std::string>              arg_call_keys;
        std::optional<std::int64_t>           callee_id;
        std::string                           callee_key;
        /** @brief 是否来自模板实例体采集的依赖虚调用点（入库 callee_key
         * 非空）。 */
        bool                        from_template_instance = false;
        MethodRef                   callee;
        bool                        callee_resolved = false;
        std::optional<std::int64_t> method_id;
        std::string                 method_key;
        Confidence                  resolution = Confidence::Fallback;
        Confidence                  evidence = Confidence::Fallback;
        std::string                 reason;
        /**
         * @brief 接收者槽的截断观测透出（HintSlot::truncated_here）：
         *        本站点的动态类型证据可能不完整（截断或传染）。
         * @internal dispatch 主路径消费契约：在 fallback_reason 追加
         *           ";slot_type_truncated"（模仿 ";candidates_truncated"
         *           的后缀拼接，既有串非空才加分号）；早退路径（indirect/
         *           not_virtual/qualified/no_callee_symbol）不加，避免破坏
         *           测试对 fallback_reason 的精确相等断言。
         */
        bool slot_type_truncated = false;
    };

    /** @brief 一次传播的完整状态。 */
    struct PropagationState
    {
        std::vector<PropagatedHint> hints;
        std::vector<PropagatedSite> sites;
        /**
         * @brief 装载期的 call_sites 原始行（site_id -> 回写前的现值）。
         * @internal 写回 diff 化的比对基准：dispatch 解析结果与行现值逐
         *           列相等时跳过 refresh_call_site（值基判定，无语义风险）。
         */
        std::vector<cg::db::CallSiteRow> source_sites;
        int                              rounds = 0;
        bool                             budget_exhausted = false;
        std::int64_t                     work_items = 0;
        /**
         * @brief 本次运行是否走增量路径（增量 = warm start + 脏闭包重算）。
         * @internal false（含一切降级形态）时与全量路径逐行为同一段代码；
         *           true 时 dispatch 按下面 site_affected 的掩码只解析受
         *           影响站点。
         */
        bool incremental = false;
        /**
         * @brief 与 sites 对齐的受影响标记（incremental 时有效）。
         * @internal affected = 站点在脏文件内 ∪ 跨文件扇入命中 ∪ 实参源
         *           漂移 ∪ 接收者槽在脏闭包内；同一 (caller, file, line)
         *           三元组按组扩张（边删除以三元组为键，同行多站点必须
         *           一起重解析）。
         */
        std::vector<char> site_affected;
        /**
         * @brief 站点五桶下标表（dispatch 消费的附加视图；sites AoS 保留）。
         * @internal 桶序即 dispatch::resolve 的早退判定链（indirect →
         *           not_virtual → qualified → no_method → virtual），桶内
         *           下标升序（稳定下标映射，不重排 AoS），与 sites 同下标
         *           域。装载物化时同步产出；dispatch 据此把逐站点早退分支
         *           换成桶级批量处理（等价性见 resolve 内注释）。
         */
        std::array<std::vector<std::uint32_t>, 5> site_buckets;
        /**
         * @brief 分段计时（微秒）：装载（表读入+warm+类型表）、边静态
         *        预解析、增量闭包/warm 回填、传播四阶段、终态物化。
         * @internal 传播段归因观测面：写入 meta（analysis_prop_*_us），
         *           `ccg stats` 读取；用于校准装载列裁剪/槽键整数化/类型集
         *           arena 化各件的预估收益（各段只在对应件上受益）。
         */
        std::int64_t load_us = 0;
        std::int64_t resolve_us = 0;
        std::int64_t closure_us = 0;
        std::int64_t arg_param_us = 0;
        std::int64_t param_fanout_us = 0;
        std::int64_t writeback_us = 0;
        std::int64_t return_flow_us = 0;
        std::int64_t finalize_us = 0;
        /**
         * @brief 虚族并集写回边数（直连槽无行时沿 overrides 族回传的边）。
         * @internal 观测面：写入 meta（analysis_prop_family_wb_edges），
         *           `ccg stats` 读取；族查询命中间数与救活面规模的直接
         *           观测，索引轮调试输出同源。口径：预解析段建边处计数
         *           （通道对数）——静态面裁剪后零投递的对也计入；实际收
         *           到族写回的槽数见 family_wb_fed_slots（双数字披露）。
         */
        std::size_t family_wb_edges = 0;
        /**
         * @brief 虚族扇投入参边数（直连形参槽不存在时沿 overrides 族投
         *        递的实参→形参边）。
         * @internal 观测面：写入 meta（analysis_prop_family_pf_edges），
         *           `ccg stats` 读取；族扇投命中面规模的直接观测，索引
         *           轮调试输出同源。口径：预解析段建边处计数（通道对
         *           数）——静态面裁剪后零投递的对也计入；实际被扇投的
         *           槽数见 family_pf_fed_slots（双数字披露）。
         */
        std::size_t family_pf_edges = 0;
        /**
         * @brief 实际收到虚族并集写回的槽数（终态物化段统计）。
         * @internal 观测面：写入 meta（analysis_prop_family_wb_slots）。
         *           与 family_wb_edges（通道对数）构成双数字披露：边数
         *           含静态面裁剪后零投递的通道对，槽数是实际投递规模。
         */
        std::size_t family_wb_fed_slots = 0;
        /**
         * @brief 实际收到入参族扇投的槽数（终态物化段统计）。
         * @internal 观测面：写入 meta（analysis_prop_family_pf_slots）。
         *           与 family_pf_edges（通道对数）构成双数字披露：边数
         *           含静态面裁剪后零投递的通道对，槽数是实际投递规模。
         */
        std::size_t family_pf_fed_slots = 0;
        /**
         * @brief 装载段细分计时（微秒）：符号投影装载与解析索引构建 /
         *        hints 行装载与槽构建（含 oracle 收敛）/ call_sites 行装载
         *        与站点构建（含文件路径解析）/ 槽索引与别名辅助表构建 /
         *        增量 warm 行装载 / 类型表构建与回填。
         * @internal 装载段逐件归因的细粒度观测面（与 load_us 同口径细分，
         *           六段之和 == load_us）：六段分别对应装载列裁剪（sites 行
         *           流与文件路径解析）、槽键整数化（槽构建与索引段）与类型
         *           集 arena 化（intern 计时段）各性能件的收益落点，写入 meta
         *           （analysis_prop_load_symbols_us 等，`ccg stats` 读取）。
         */
        std::int64_t load_symbols_us = 0;
        std::int64_t load_hints_us = 0;
        std::int64_t load_sites_us = 0;
        std::int64_t slot_index_us = 0;
        std::int64_t warm_us = 0;
        std::int64_t intern_us = 0;
    };

    /**
     * @brief 站点五桶号（PropagationState::site_buckets 的下标语义）。
     *
     * @internal 与 dispatch::resolve 的早退判定链同序：indirect →
     *           not_virtual → qualified → no_method → virtual。
     */
    inline constexpr std::size_t SITE_BUCKET_INDIRECT = 0;
    inline constexpr std::size_t SITE_BUCKET_NOT_VIRTUAL = 1;
    inline constexpr std::size_t SITE_BUCKET_QUALIFIED = 2;
    inline constexpr std::size_t SITE_BUCKET_NO_METHOD = 3;
    inline constexpr std::size_t SITE_BUCKET_VIRTUAL = 4;

    /**
     * @brief 站点的五桶分类（本函数是判据链的单一事实源）。
     *
     * 装载物化（propagate 终态填充 site_buckets）与 dispatch 的现场分桶
     * 兜底共用本判据——既往两处三元链逐字镜像仅靠注释互锚，漂移即两路
     * 分桶不一致（桶序与等价性论证见 PropagationState::site_buckets）。
     */
    [[nodiscard]]
    inline auto classify_site(const PropagatedSite& s) -> std::size_t
    {
        return s.indirect                 ? SITE_BUCKET_INDIRECT
               : !s.is_virtual            ? SITE_BUCKET_NOT_VIRTUAL
               : s.qualified              ? SITE_BUCKET_QUALIFIED
               : !s.method_id.has_value() ? SITE_BUCKET_NO_METHOD
                                          : SITE_BUCKET_VIRTUAL;
    }

    /**
     * @brief analysis_slots 行版本戳（导出形：写回侧与装载侧共用）。
     *
     * @internal 槽表语义/形状变更时递增；装载时任一行失配即整体降级
     *           全量（ver 失配整体重算兜底）。ver=2：写回行
     *           （OutParamFlow/FieldFlow）的 related_var 从槽级单值改为
     *           行级多源并集边——旧库槽终态缺失这些并集值，必须整体重算。
     *           ver=3：写回边的直连失败回退引入虚族并集（overrides 族内
     *           同位置形参槽的类型并集回传，reason=out_param_family）——
     *           旧库槽终态缺失族并集值，必须整体重算。ver=4：实参→形参
     *           流的直连失败回退引入虚族扇投（被调解析到无体声明时实参
     *           类型沿 overrides 族并入每个有体 override 的同位置形参
     *           槽）——旧库槽终态缺失扇投值，必须整体重算。ver=5：族边
     *           静态面裁剪（family_face_of）把模板壳主模板键从
     *           "整体不裁"改为"跳过、由壳 pointee 实参键立界"——旧库槽
     *           终态缺失新裁剪效果（壳槽 may 并集更宽），必须整体重算。
     *           ver=6：后代闭包折算 specializes 特化边（CRTP 模板基的真
     *           实现进 allowed 面）+ 族边裁剪全批面外对称守卫（整体不
     *           裁）——旧库槽终态缺失折算与守卫效果，必须整体重算。
     *           ver=7：写回族并集的成员门槛从"带写回行"放宽为"有体成员
     *           槽"（转发出参形态的实现贡献槽终态）；形参补发 Declared
     *           静态面行（形参槽立族边裁剪的证明界）——旧库槽终态缺失
     *           放宽后的族并集值与形参静态面，必须整体重算。
     *           ver=8：写穿性三闸（壳拷贝/move 构造的 pointee 别名边 /
     *           工具写回与出参壳取址写回的补采行 / iid 锁的接口级类型行
     *           与 face 声明面）——旧库槽终态缺失别名边、补采行与接口
     *           键值，必须整体重算。iid 行的派生闭包展开在真库实测触
     *           发未定位崩溃后整体熔断（见行流段的熔断注释）。
     *           ver=9：槽终态表的键从文本（属主键、变量名、拼接的源槽
     *           键）换成字符串表编号，类型集从"本轮字典序名次编号"换成
     *           字符串表里的稳定编号——旧库槽终态的编号含义不同，必须整
     *           体重算。
     *           ver=10：函数签名哈希改按类型骨架写法计算，槽属主键里的
     *           签名哈希后缀随之改变，旧库槽终态必须整体重算。
     */
    inline constexpr int analysis_slots_ver = 10;

    /**
     * @brief 增量计划：调用方装配的脏集与旧边见证 + 运行后的判定。
     *
     * @internal 调用方（dispatch_commit）填输入侧；run() 填 degraded/closure
     *           与各观测值。上一轮结果不论来自驻留、快照还是整表读，都落
     *           进每条槽的记录，写回比较在传播收尾完成；整表读出的行集留
     *           在 warm 成员里，只给驻留接管与消失槽的删除扫描用。任何资
     *           格检查失败（ver 失配、warm 缺行、闭包超预算）都只把
     *           degraded 置位——run() 随即按与全量完全相同的路径执行，
     *           语义零分叉（fold_dups → force_all 同范式）。
     */
    struct IncrementalPlan
    {
        /** @brief 调用方是否尝试增量（false = 直接全量，run 不读其余字段）。 */
        bool active = false;
        /** @brief 脏文件集（阶段 A 重写/新增/失败/缺失/抹除的全部 fid）。 */
        const std::unordered_set<cg::db::FileId>* dirty_files = nullptr;
        /** @brief 脏文件被删站点的旧被调用者键（capture_analysis_purge）。 */
        const std::vector<std::string>* prev_callee_keys = nullptr;
        /** @brief 脏文件被删线索行涉及的旧槽（槽的稳定编号；由
         *         capture_analysis_purge 捕获）。 */
        const std::vector<cg::db::SlotId>* prev_slots = nullptr;
        /** @brief 脏文件已删除符号的 unique_key（外部扇入站点的旧指向）。 */
        const std::vector<std::string>* doomed_keys = nullptr;
        /** @brief 脏文件已删除符号的非限定名（`fn` 消费者的保守匹配面）。 */
        const std::vector<std::string>* doomed_names = nullptr;
        /** @brief extends/overrides 边集相对上次提交是否变化（摘要判定）。 */
        bool hierarchy_changed = false;
        /** @brief 脏闭包预算（槽+站点数）：超限降级全量。 */
        std::size_t closure_budget = 16'000;
        // ---- 输出侧（run() 填）----
        bool degraded = false;
        /** @brief 降级原因（可观测性；空 = 未降级）。 */
        std::string degrade_reason;
        std::size_t closure = 0;
        /**
         * @brief 预装载的 warm 行（跨提交驻留命中时由调用方提供）。
         * @internal 与全表 all_analysis_slots 读出的行集恒等的前提是调用
         *           方的驻留协议（analysis_slots 的写入方唯一是提交段，
         *           驻留在每次写回后按本批终态同步；持有权随 update_claim
         *           租约——claim 快照的持有者变化即弃）。nullptr = 无驻留，
         *           自行全表读（既有路径）。
         */
        const cg::db::SlotRowMap* warm_preloaded = nullptr;
        /**
         * @brief 本批 warm 的实际来源视图（run 填）：驻留命中时指向
         *        warm_preloaded，否则指向内部 warm 成员。
         * @internal 收尾的驻留接管与消失槽的删除扫描消费它（代替直接读
         *           warm 成员——两条装载路径下都指向本批权威行集）。
         */
        const cg::db::SlotRowMap* warm_loaded = nullptr;
        /**
         * @brief 本批 warm 是否来自快照恢复（run 填；写侧消费）。
         * @internal 快照路径的上一轮结果在每条槽记录里，不物化成 SQL 形
         *           态的行集（warm_loaded 为空）；驻留协议以 SQL 行形态为
         *           唯一语汇——写侧据此禁用驻留接管，消失槽的删除改走
         *           snap_vanished。
         */
        bool warm_from_snap = false;
        /**
         * @brief 装载成功的 warm 行（键 = 槽的稳定编号）；供收尾的驻留
         *        接管与消失槽的删除扫描使用（写回比较在传播收尾做，基准
         *        是槽记录里的上一轮结果，不读这组行）。
         * @internal 仅无驻留路径填充；有驻留时本成员保持空，消费经
         *           warm_loaded。
         */
        cg::db::SlotRowMap warm;
        // ---- 快照恢复（读侧）与快照落盘（写侧）：均由 dispatch_commit
        // 装配；失败/未装配不影响增量资格——快照是装载优化，资格判定
        // （ver/warm-empty/闭包预算）与其正交。----
        /**
         * @brief 快照恢复请求（nullptr = 不尝试；路径与库里记着的哈希、
         *        字节数由调用方装配）。
         * @internal 调用方只在文件库且库里有哈希键时装；装了之后由 run
         *           里的 try_restore_snapshot 逐项判定——非增量批与
         *           hierarchy_changed 的批不尝试（extends 边变化使
         *           out_param_this 槽的装载期派生展开过时，必须全量装载）。
         */
        const snap::RestoreRequest* snap_request = nullptr;
        /**
         * @brief 快照装配目标（nullptr = 本批不落盘；run 在装载段收尾与
         *        finalize 各合成一次；序列化与整体哈希由调用方在写回事
         *        务内完成，落盘在事务提交成功之后——先库后快照）。
         */
        snap::SnapshotData* snap_dump = nullptr;
        /** @brief 快照恢复观测（run 填；miss 时 hit 为假、原因入串）。 */
        bool         snap_hit = false;
        std::string  snap_miss_reason;
        std::int64_t snap_restore_us = 0;
        /** @brief 指纹对称差报出的脏文件数（快照写后库指纹变化过的文件）。 */
        std::size_t snap_dirty_files = 0;
        /** @brief 快照恢复后剔除重建的槽数（半脏/符号消失槽）。 */
        std::size_t snap_rebuilt_slots = 0;
        /**
         * @brief 快照里有、本批结果里没有的槽（run 填；仅快照路径）。
         * @internal 写回按它删除槽终态表里的行，代替"上一轮行集里有、
         *           本批结果里没有"的那一遍扫描。
         */
        std::vector<cg::db::SlotId> snap_vanished;
    };

} // namespace cg::analysis
