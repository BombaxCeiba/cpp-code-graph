/**
 * @module cg.analysis.collect.resolve
 *
 * @brief 走查器继承链的解析层：带缓存的判据（取址方法、指针壳、透传点、
 *        透明转发）、槽与函数目标键、iid 锁定结果、取址证据。类 WalkerResolve
 *        继承 WalkerShape。
 */
export module cg.analysis.collect.resolve;

import std;
import cg.clang.capi.model;
import cg.clang.capi.cursor;
import cg.clang.capi.type;
import cg.clang.capi.instwalk;
import cg.analysis.model;
import cg.analysis.collect.common;
import cg.analysis.collect.shape;

export namespace cg::analysis
{

    namespace collect_detail
    {

        using ::CXCursor;
        using ::CXCursorKind;

        /**
         * @brief 标准库恒等转发函数名名单（依赖调用无从取得被调声明时按
         *        名字与单实参形状兜底剥层）。
         */
        inline constexpr std::string_view IDENTITY_FORWARD_NAMES[] = {
            "forward",
            "move",
            "as_const"};

        struct WalkerResolve : public WalkerShape
        {
            using WalkerShape::WalkerShape;

            /**
             * @brief 构造函数的形参里绑定 own 模板形参的那些（T** 形参）。
             *
             * @internal 形参位置只数形参声明；每个命中的形参各记一条，
             *           多于一条时调用方整体放弃。
             */
            [[nodiscard]]
            static auto ctor_tp_bindings(const CXCursor& ctor, int own_count)
                -> std::vector<OutparamCtorBinding>
            {
                std::vector<OutparamCtorBinding> out;
                int                              pos = -1;
                for_each_child(
                    ctor,
                    [&](const CXCursor& p)
                    {
                        if (cg::clang::kind(p) != CXCursor_ParmDecl)
                        {
                            return;
                        }
                        ++pos;
                        const int i = tp_index_of_pointee(p, 2, own_count);
                        if (i >= 0)
                        {
                            out.push_back({i, pos});
                        }
                    });
                return out;
            }

            /**
             * @brief 写回方法的唯一形参所绑定的 own 模板形参下标。
             *
             * @internal 形参声明必须恰一个，且它的类型（剥一层）指向 own
             *           模板形参；不是这个形态时为空。
             */
            [[nodiscard]]
            static auto writeback_tp_index(
                const CXCursor& method,
                int             own_count) -> std::optional<int>
            {
                int parm_count = 0;
                int index = -1;
                for_each_child(
                    method,
                    [&](const CXCursor& p)
                    {
                        if (cg::clang::kind(p) != CXCursor_ParmDecl)
                        {
                            return;
                        }
                        ++parm_count;
                        if (index < 0)
                        {
                            index = tp_index_of_pointee(p, 1, own_count);
                        }
                    });
                if (parm_count != 1 || index < 0)
                {
                    return std::nullopt;
                }
                return index;
            }

            /**
             * @brief 取址语义方法判据（X.M() 的 M 返回 "&operator->
             * 槽位"）。
             *
             * 输入方法游标（调用点的 referenced 或模板 pattern 声明均可；特化
             * 游标先经 specialized 归一到 pattern——pattern 成员对 specialized
             * 回答 InvalidFile 垃圾，按无效回退原游标）。四条合取（首条保证两
             * 端同处 pattern 主语境，编号一致）：
             *   方法非模板——pattern 的 kind 必须是
             * CXXMethod（FunctionTemplate 直拒——成员模板形参 U 会被重编号为
             * type-parameter-0-0 与类 形参 T 撞拼写，实测假阳性）；
             * 所属类指针式——语义父类（特化先归一到类模板
             * pattern）有 operator->，其结果 canonical 为 Pointer 且 pointee
             * spelling 含 "type-parameter-"（记拼写 P）；方法结果 canonical
             * 为双层指针 Pointer(Pointer(...))；最内 pointee 拼写 ==
             * P 字符串相等。 通过后用 compare_member_chains 比对
             * operator-> 与方法的 return 成员链。
             *
             * @internal 已知 FN（漏收方向，不产边）：operator-> 在基类而方法在
             * 派生类（类 pattern 查找无基类回溯）；const T* operator-> 与
             * T** 并存（最内拼写比对挡，'const type-parameter-0-0' !=
             * 'type-parameter-0-0'）；void** 返回（最内拼写比对挡，inner 是
             * 'void'）；非模板指针式类（所属类指针式条件挡）。
             * 消费端守卫与置信分层属派发管线，不在本函数。
             *
             * @return 四条件通过时携带成员链比对结论；否则为空（不激活）。
             */
            [[nodiscard]]
            static auto is_addressof_method(const CXCursor& method)
                -> std::optional<AddressofMethod>;

            /** @brief 指针式类判据的 usr 缓存包装。 */
            [[nodiscard]]
            auto is_pointer_shell_cached(const CXCursor& cls) -> bool
            {
                const std::string key = cg::clang::usr(cls);
                auto              it = shell_cache_.find(key);
                if (it == shell_cache_.end())
                {
                    it = shell_cache_.emplace(key, is_pointer_shell_class(cls))
                             .first;
                }
                return it->second;
            }

            /**
             * @brief 指针式壳 pattern 的直属 T* 存储字段（恰一个 own 形参
             *        下标命中的字段；多候选 no-op）。
             *
             * @internal 与 is_pointer_shell_class 的存储面守卫同一判据源
             *           （canonical 剥一层 = own 模板形参下标）；多 T* 字段
             *           无法证明唯一存储位，整类不发（宁漏勿猜）。结果按
             *           pattern usr 缓存。tp_index 供壳工厂模板实参直取的
             *           pointee 位对齐。
             */
            [[nodiscard]]
            auto shell_tp_field_slot(const CXCursor& pattern)
                -> std::optional<ShellTpField>;

            /**
             * @brief 透传壳的 pointee 实参位（按声明在该实例上的游标判定）。
             *
             * @internal 接收者静态类型是透传壳类的站点（壳类模板实例作接收者
             *           声明类型）：壳的 pointee 家族才是虚派发的真实动态面。
             *           判据与透传 getter 同族——主模板上存在零参方法且返回
             *           类型 canonical 引用 own 模板形参（值/一层指针收紧：T**
             *           出参地址形态不剥，与消费侧透传剥壳同一口径）；全部命中
             *           方法必须收敛到同一 own 形参下标（多 getter 各指不同形参
             *           时无法证明唯一 pointee，整类放弃——宁漏勿猜）。own 下标
             *           域（直接 TemplateTypeParameter 子序）保证该位是类型实参
             *           位：非类型形参前置的壳（下标域拒绝）与值实参壳都定位不
             *           到可剥的实参位。主模板不要求界内（结构判据与代码位置无
             *           关，标准库壳同享）。结果按主模板 usr 缓存。
             * @return 实参位下标；非透传壳/非类模板/多下标不收敛为空。
             */
            [[nodiscard]]
            auto passthrough_pointee_index(const CXCursor& typed)
                -> std::optional<int>;

            /**
             * @brief 声明期容器元素槽：发 Declared 元素行（static_types = 元素
             *        记录 key，type_keys 恒空——声明期元素类型只进静态面）并
             *        登记闸门。
             *
             * @internal gate_only：元素是函数指针/std::function（无记录 key、
             * 静态面无内容可发）时只登记闸门——目标集完全来自动态写入
             * （下标存函数 / push_back 函数），与"元素是记录"的静态声明互补。
             */
            void register_container_elem(
                const std::string&               owner,
                const std::string&               var,
                const std::string&               elem_key,
                const cg::clang::SourceLocation& loc,
                bool                             gate_only = false)
            {
                if (owner.empty() || var.empty()
                    || (elem_key.empty() && !gate_only))
                {
                    return;
                }
                if (!elem_key.empty())
                {
                    TypeHintRec hint = make_hint(
                        owner,
                        std::string{container_elem_slot_prefix} + var,
                        loc);
                    hint.static_types = {elem_key};
                    emit_hint(std::move(hint));
                }
                elem_slots_.insert(elem_slot_key(owner, var));
            }

            [[nodiscard]]
            auto elem_slot_registered(
                std::string_view owner,
                std::string_view var) const -> bool
            {
                return elem_slots_.contains(elem_slot_key(owner, var));
            }

            /**
             * @brief lambda 跨域记名闸：声明的所属函数体与采集语境函数不是同
             *        一实体时拒绝记名（断链，漏优于错）。
             *
             * @internal 首版语义把 lambda 体内语句按外层函数语境采集：捕获引
             *           用解析回外层声明，所属函数与语境一致，照常记名；同名
             *           遮蔽形态（lambda 体内声明局部/形参遮蔽外层名字）的引
             *           用解析到 lambda 内声明，所属函数是其调用运算符，与语
             *           境函数不同——记名会把内层证据错连进外层槽（裸名同域
             *           join）。判据全 AST 形态（语义父级链 + 游标同一实体比
             *           较），零项目命名。语境关闭（host_fn_ 空，命名空间级
             *           初始化）与无函数宿主声明（全局/成员）不属跨域形态，
             *           放行保持既有语义。消费面：slot_ref_of（ref_var_name
             *           委托）、赋值 LHS 直取名、describe_receiver 接收者名、
             *           local_var/parameter 声明口共五处记名点；describe_
             *           receiver 处只断名字 join，接收者声明的静态类型面照常
             *           保留——静态面是该声明的正确证据，不是错连源。
             */
            [[nodiscard]]
            auto cross_fn_body_decl(const CXCursor& decl) -> bool
            {
                if (cg::clang::is_null(host_fn_) || is_invalid_cursor(host_fn_))
                {
                    return false;
                }
                const CXCursor owner = owning_function_of(decl);
                if (cg::clang::is_null(owner) || is_invalid_cursor(owner))
                {
                    return false;
                }
                return !cg::clang::equal_cursors(owner, host_fn_);
            }

            /**
             * @brief 槽引用的解析域：字段域优先，其次 DeclRef 全局变量
             *        域，最后函数域兜底。
             */
            [[nodiscard]]
            auto resolve_slot_owner(const CXCursor& expr) -> std::string
            {
                const CXCursor deref = unwrap_expr(expr);
                if (cg::clang::kind(deref) == CXCursor_DeclRefExpr)
                {
                    const CXCursor var = cg::clang::referenced(deref);
                    if (!cg::clang::is_null(var)
                        && cg::clang::kind(var) == CXCursor_VarDecl)
                    {
                        const std::string gk = global_var_key_of(var);
                        if (!gk.empty())
                        {
                            return gk;
                        }
                    }
                }
                return {};
            }

            /**
             * @brief 实参表达式若是项目内函数调用，返回其延迟返回槽描述符。
             *
             * @internal `set(make())` 的实参不能把 `make` 的声明返回类型当作
             * 动态证据（那是静态类型）；它只能经 `make` 的 `#ret` 槽在全局
             * 固定点传播。这里记录“调用的是谁”，由 propagate
             * 在整库符号表上解析。 传播。这里记录“调用的是谁”，由 propagate
             * 在整库符号表上解析。
             */
            [[nodiscard]]
            auto call_result_key(const CXCursor& e) -> std::string
            {
                // 穿透显式转型：`static_cast<I*>(make())` 的返回槽是 make 的
                // #ret，不是转型目标类型。
                const CXCursor cur = strip_casts(e);
                if (cg::clang::kind(cur) != CXCursor_CallExpr
                    || is_operator_call(cur))
                {
                    return {};
                }
                const CXCursor ref = referenced_callable(cur);
                if (cg::clang::is_null(ref)
                    || cg::clang::kind(ref) == CXCursor_Constructor)
                {
                    return {}; // 构造无返回槽；其证据走实参/初始化路径
                }
                if (!under_roots(norm(cg::clang::location(ref)), opt))
                {
                    return {};
                }
                return encode_method_ref(method_ref_of(ref));
            }

            /**
             * @brief 透传 getter 调用的对象表达式；非透传 getter 形态为空游标。
             *
             * @internal 判据与登记（passthrough_wrapper_decl / is_passthrough_
             * getter）同源（零项目名参与，canonical type-parameter- 标记不可伪
             * 造）：被调用方法归一到类模板 pattern 后命中零参 + 返回 own 模板
             * 形参。对象表达式取被调用成员表达式的基子（隐式 this 无子 = 空
             * 游标，由调用方放弃——宁漏勿猜）。
             */
            [[nodiscard]]
            static auto passthrough_getter_object(const CXCursor& call)
                -> CXCursor;

            /**
             * @brief iid 锁成员模板调用的接口记录（recv.As`<IFace>`(
             *        IidOf`<IFace>`()) 家族）；不适格为空游标。
             *
             * @internal 四闸纯结构（零名字）：被调是 CXXMethod；调用恰一个
             *           显式类型模板实参（TypeRef 子）且是含纯虚直属成员
             *           的记录（接口性）；被调结果类型一级剥层后与该接口
             *           同记录（pattern 归一比对）；存在模板实参同为该接
             *           口的 iid 令牌实参（QI 契约锚点——结果由接口身份
             *           限定）。命中返回调用点实参游标（record_key_of_decl
             *           负责域归一）。
             */
            [[nodiscard]]
            auto iid_locked_call_result(const CXCursor& call) -> CXCursor;

            /**
             * @brief 透明转发函数范式判据（全 AST 形态，零名字白名单）。
             *
             * @internal 定义：函数体恰一条 return，return 表达式是对某形参的
             * 引用转换（cast），且函数返回类型是引用——返回的引用与形参实参
             * 指称同一对象，其一切调用点可视同实参本身（transparent
             * forwarder）。覆盖面自动含标准库 move/forward/as_const 与项目自
             * 定义转发助手——其本质就是"函数体内 static_cast 到
             * 引用"，不按名字枚举。
             * 边界（宁漏勿猜，逐条拒收）：定义不可见（纯声明）不判；body 除
             * return 外还有其它语句（StaticAssert 与只含类型别名的 DeclStmt
             * 放行——`using U = ...; return static_cast<U&&>(t);` 是标准库
             * move 的书写形态，纯别名无运行期效果；含变量声明的 DeclStmt 拒）
             * 不判；多 return 不判；return 无/多表达式不判；cast 形态限
             * CXXStaticCastExpr/CXXConstCastExpr（引用绑定语义；C 风格与
             * reinterpret_cast 拒——后者是位重解释，值同一性无从保证）；返回
             * 类型非引用（按值转换返回拷贝）不判——引用证据取函数返回类型的
             * raw kind（依赖名的引用经 canonical 化会折叠成 Unexposed，表达式
             * 侧 cast 类型同样被依赖糖折叠，二者都不可靠，实测
             * `T&&` 返回的 raw kind 稳定为 RValueReference）；操作数不是本函
             * 数形参（返回字段/全局的 getter 不是转发器）不判。结论按函数
             * usr 记忆化（forwarder_cache_，TU 内一次）。
             *
             * @return 透明形参位（0 基）；非转发器返回 nullopt。
             */
            [[nodiscard]]
            auto transparent_forwarder_param(const CXCursor& fn)
                -> std::optional<int>;

            /**
             * @brief 透明转发调用视同实参本身：e 是透明转发器调用时返回其透明
             *        形参位的实参，否则原样返回 e。
             *
             * @internal 范式判据见 transparent_forwarder_param（零名字——标准
             * 库 move/forward 与自定义助手同判）。按“调用结果”处理转发调用会
             * 丢掉实参的变量名/返回槽；剥一层后实参交给 arg_vars/return-slot。
             * 实参位不足（默认参数/包展开形态）按原表达式返回，宁漏勿猜。
             */
            [[nodiscard]]
            auto identity_wrapper_operand(const CXCursor& e) -> CXCursor;

            /**
             * @brief iid 令牌实参（零值实参的模板调用、第 0 模板实参是记
             *        录、对应形参是记录值/引用位）。
             *
             * @internal 身份描述符经值/const 引用传递的结构面（iid 契约
             *           锚点）：零名字参与。
             */
            [[nodiscard]]
            auto is_iid_token_of(const CXCursor& arg, const CXCursor& param)
                -> CXCursor
            {
                const CXCursor iface = iid_token_template_record(arg);
                if (cg::clang::is_null(iface) || is_invalid_cursor(iface)
                    || !has_pure_virtual_member(iface))
                {
                    return CXCursor{};
                }
                // iid 位形参是记录值/引用（身份描述符类型）。
                const CXCursor by_ref = cg::clang::pointee_declaration(param);
                const CXCursor param_rec =
                    cg::clang::is_null(by_ref)
                        ? cg::clang::type_declaration(param)
                        : by_ref;
                if (cg::clang::is_null(param_rec)
                    || is_invalid_cursor(param_rec)
                    || !cg::clang::is_record_kind(cg::clang::kind(param_rec)))
                {
                    return CXCursor{};
                }
                return iface;
            }

            /**
             * @brief 构造调用的单实参绑定操作数：隐式转换构造或 lambda 闭包
             *        的拷贝/移动构造；其余构造返回空游标。
             *
             * @internal 只穿过两类单参构造：界外类模板特化上的非显式转换
             *           构造（标准函数包装器等），以及项目内 lambda 闭包的
             *           拷贝/移动构造（移动语义会把闭包构造折叠在包装构造
             *           内部）。项目内包装类的构造、多参构造、显式构造与
             *           无法确认的类一律停下，宁漏勿猜。
             */
            [[nodiscard]]
            auto constructor_binding_operand(
                const CXCursor& call,
                const CXCursor& ctor) -> CXCursor;

            /**
             * @brief 构造声明是否带显式说明符。
             *
             * @internal 先读声明前导源文本识别 `explicit` 词元；取不到前导
             *           文本时退回打印声明体的签名段。只服务转换构造的隐式
             *           绑定判据。
             */
            [[nodiscard]]
            static auto constructor_is_explicit(const CXCursor& ctor) -> bool;

            /**
             * @brief 表达式的函数目标 key（def 事件提取）。
             *
             * @internal 来源：`&fn`（UO_AddrOf 包 DeclRef 函数）、裸函数名
             *           （DeclRef 函数 = 隐式转指针）、LambdaExpr（登记后取其
             *           operator() key），以及隐式转换构造绑定层（界外类模板
             *           特化上的单参非显式转换构造、lambda 闭包拷贝/移动
             *           构造）；已实例化体的转换函数调用链与透明转发调用按
             *           形态归一，深度有界。经变量中转/取值不透——那是槽消费
             *           的活（宁漏勿猜）。显式构造、多参构造、项目内包装类与
             *           无法确认的包装停下；函数定义在界外时返回空（无处可
             *           连）。require_definition 为真时只接受本翻译单元可见定义
             *           的函数，避免声明位置键与定义位置符号键在跨翻译单元写
             *           实例桥时互相抢先。
             */
            [[nodiscard]]
            auto function_target_key(
                const CXCursor& expr,
                bool            require_definition = false) -> std::string;

        protected:
            /**
             * @brief 沿透明转发包装、隐式转换构造绑定与转换函数调用链下探
             *        到最内层表达式。
             *
             * @internal strip_extra_casts 为真时每层额外剥显式转换，
             *           descend_member_chain 为真时按成员引用与转换垫层下探
             *           首子；依赖语境下无确定被调的恒等转发调用按单实参
             *           形状与标准名名单兜底剥开。
             */
            [[nodiscard]]
            auto peel_transparent_wrappers(
                const CXCursor& expr,
                bool            strip_extra_casts,
                bool            descend_member_chain,
                int             max_depth) -> CXCursor;

        private:
            /**
             * @brief 依赖调用若无确定被调且形态是单实参标准恒等转发调用，
             *        返回其实参；否则原样返回调用游标。
             */
            [[nodiscard]]
            static auto dependent_identity_operand(const CXCursor& call)
                -> CXCursor;

        protected:
            /**
             * @brief 被调解析结果：第一项是目标函数唯一键，第二项是目标模板
             *        实例编号；解析不到目标键时两项均为空串。
             */
            using ResolvedTarget = std::pair<std::string, std::string>;

            /**
             * @brief 把函数声明游标归一为主模板、定位定义并取唯一键与目标实例
             *        编号。
             *
             * @internal require_definition 为真时没有定义即返回空；为假时
             *           允许退回声明游标取键（声明须在项目根内）。定义取
             *           原游标的 definition_of，函数模板另查直属定义子游标
             *           （含构造子游标）。解析到特化而特化本体没有自身定义
             *           时返回空目标，不回落到主模板。被调是项目模板实例
             *           且取键折回主模板时，经 template_instance_of 取目标
             *           实例编号；显式特化自己的定义、非模板目标与构造函数
             *           不记目标实例编号。
             *
             * @param ref                被调引用游标（未折叠的原始引用）。
             * @param require_definition 是否要求目标有定义。
             * @param allow_constructor  是否接受构造函数目标。
             * @param call 调用表达式游标；为空时不取目标实例编号。
             */
            [[nodiscard]]
            auto resolve_function_target(
                const CXCursor& ref,
                bool            require_definition,
                bool            allow_constructor,
                const CXCursor* call) -> ResolvedTarget;

        public:
            /**
             * @brief 取址边采集：&Class::method / &free_fn 记取址证据行。
             *
             * @internal 数据契约与消费方（cg::db::address_taken_hints + cli
             * 标注） 对齐：source = AddressOfObject(6) 且 related_key =
             * 被取址符号的 unique_key 文本（&obj 对象行 related_key
             * 恒空，天然区分），var_name 用 #addr 保留槽名（propagate
             * 按槽名跳过）。unique_key 优先按定义 游标计算（与 cg.extract
             * 逐字节一致）；本 TU 只见声明/特化游标时可 能与符号表 key
             * 不匹配——消费方按精确文本匹配，查不到就空（宁漏 勿误，契约声明的
             * fallback）。取址对象必须是方法/函数引用 （DeclRefExpr 或无基
             * MemberRefExpr，穿透 UnexposedExpr）； &obj / &*p / &arr[i]
             * 不在采集面。AST 廉价闸在前（操作数形态 + 引用种类），"&" token
             * 确认最后做，避免对全部一元表达式花 token 化
             * 成本。渲染展示不在本簇。
             */
            void address_of_evidence(const CXCursor& c, const Ctx& ctx);
        };

        auto WalkerResolve::is_addressof_method(const CXCursor& method)
            -> std::optional<AddressofMethod>
        {
            CXCursor pm = cg::clang::specialized_template(method);
            if (is_invalid_cursor(pm) || cg::clang::is_null(pm))
            {
                pm = method; // pattern 游标：specialized 只回垃圾
            }
            if (cg::clang::kind(pm) != CXCursor_CXXMethod)
            {
                return std::nullopt; // 方法非模板条件拒
            }
            CXCursor cls = cg::clang::semantic_parent(pm);
            if (cg::clang::is_null(cls) || is_invalid_cursor(cls)
                || !cg::clang::is_record_kind(cg::clang::kind(cls)))
            {
                return std::nullopt;
            }
            const CXCursor primary = cg::clang::specialized_template(cls);
            if (!cg::clang::is_null(primary) && !is_invalid_cursor(primary)
                && cg::clang::is_record_kind(cg::clang::kind(primary)))
            {
                cls = primary; // 特化归一到类模板 pattern
            }
            // 类 pattern 直属的 operator->（无基类回溯，已知 FN）。
            CXCursor    arrow{};
            std::string p_spelling;
            for_each_child(
                cls,
                [&](const CXCursor& ch)
                {
                    if (!p_spelling.empty())
                    {
                        return; // 已命中：找到即停（其余子节点只做守卫判空）
                    }
                    const CXCursorKind k = cg::clang::kind(ch);
                    if ((k != CXCursor_CXXMethod
                         && k != CXCursor_FunctionTemplate)
                        || cg::clang::spelling(ch) != "operator->")
                    {
                        return;
                    }
                    if (const auto pointee =
                            cg::clang::canonical_result_pointee_spelling(ch, 1);
                        pointee
                        && pointee->find("type-parameter-")
                               != std::string::npos)
                    {
                        arrow = ch;
                        p_spelling = *pointee;
                    }
                });
            if (p_spelling.empty())
            {
                return std::nullopt; // 所属类非指针式
            }
            const auto inner =
                cg::clang::canonical_result_pointee_spelling(pm, 2);
            if (!inner || *inner != p_spelling)
            {
                return std::nullopt; // 结果非双层指针，或最内拼写不匹配
            }
            AddressofMethod out;
            out.chain = compare_member_chains(arrow, pm);
            return out;
        }

        auto WalkerResolve::shell_tp_field_slot(const CXCursor& pattern)
            -> std::optional<ShellTpField>
        {
            if (cg::clang::is_null(pattern) || is_invalid_cursor(pattern))
            {
                return std::nullopt;
            }
            const std::string key = cg::clang::usr(pattern);
            if (const auto it = shell_field_cache_.find(key);
                it != shell_field_cache_.end())
            {
                return it->second;
            }
            int own_count = 0;
            for_each_child(
                pattern,
                [&](const CXCursor& ch)
                {
                    if (cg::clang::kind(ch) == CXCursor_TemplateTypeParameter)
                    {
                        ++own_count;
                    }
                });
            std::optional<ShellTpField> hit;
            bool                        ambiguous = false;
            if (own_count > 0)
            {
                for_each_child(
                    pattern,
                    [&](const CXCursor& ch)
                    {
                        if (ambiguous
                            || cg::clang::kind(ch) != CXCursor_FieldDecl)
                        {
                            return;
                        }
                        const auto core =
                            cg::clang::canonical_pointee_spelling(ch, 1);
                        if (!core || own_tp_index(*core, own_count) < 0)
                        {
                            return;
                        }
                        if (hit.has_value())
                        {
                            ambiguous = true; // 多 T* 字段：不唯一
                            hit = std::nullopt;
                            return;
                        }
                        hit = ShellTpField{
                            own_tp_index(*core, own_count),
                            std::string{cg::clang::spelling(ch)}};
                    });
            }
            shell_field_cache_.emplace(key, hit);
            return hit;
        }

        auto WalkerResolve::passthrough_pointee_index(const CXCursor& typed)
            -> std::optional<int>
        {
            const CXCursor decl = cg::clang::type_declaration(typed);
            if (cg::clang::is_null(decl) || is_invalid_cursor(decl))
            {
                return std::nullopt;
            }
            const CXCursor primary = cg::clang::specialized_template(decl);
            if (cg::clang::is_null(primary) || is_invalid_cursor(primary)
                || cg::clang::kind(primary) != CXCursor_ClassTemplate)
            {
                return std::nullopt;
            }
            const std::string key = cg::clang::usr(primary);
            if (const auto it = passthrough_pointee_cache_.find(key);
                it != passthrough_pointee_cache_.end())
            {
                return it->second;
            }
            int own_count = 0;
            for_each_child(
                primary,
                [&](const CXCursor& ch)
                {
                    if (cg::clang::kind(ch) == CXCursor_TemplateTypeParameter)
                    {
                        ++own_count;
                    }
                });
            std::optional<int> arg;
            bool               diverged = false;
            if (own_count > 0)
            {
                for_each_child(
                    primary,
                    [&](const CXCursor& ch)
                    {
                        if (diverged
                            || cg::clang::kind(ch) != CXCursor_CXXMethod)
                        {
                            return;
                        }
                        const int hit = is_passthrough_getter(ch, own_count, 1);
                        if (hit < 0)
                        {
                            return;
                        }
                        if (arg.has_value() && *arg != hit)
                        {
                            arg = std::nullopt; // 多下标不收敛：整类放弃
                            diverged = true;
                            return;
                        }
                        arg = hit;
                    });
            }
            passthrough_pointee_cache_.emplace(key, arg);
            return arg;
        }

        auto WalkerResolve::passthrough_getter_object(const CXCursor& call)
            -> CXCursor
        {
            if (cg::clang::kind(call) != CXCursor_CallExpr)
            {
                return CXCursor{};
            }
            const CXCursor ref = cg::clang::referenced(call);
            if (cg::clang::is_null(ref))
            {
                return CXCursor{};
            }
            const CXCursor fn = pattern_function_of(ref);
            if (cg::clang::kind(fn) != CXCursor_CXXMethod)
            {
                return CXCursor{};
            }
            const CXCursor cls = pattern_class_of(fn);
            if (cg::clang::is_null(cls)
                || cg::clang::kind(cls) != CXCursor_ClassTemplate)
            {
                return CXCursor{};
            }
            int own_count = 0;
            for_each_child(
                cls,
                [&](const CXCursor& ch)
                {
                    if (cg::clang::kind(ch) == CXCursor_TemplateTypeParameter)
                    {
                        ++own_count;
                    }
                });
            // 消费侧收紧到值/一层指针（T、T*）：返回 T** 的取址形态（此
            // 类方法族，登记侧照收）语义是"出参槽地址"不是透传值——值槽/链式接
            // 收者按透传消费会把 pointee 类型灌进出参地址槽（污染）；出参
            // 面已有 addressof/取址实参专门路径。
            if (own_count == 0 || is_passthrough_getter(fn, own_count, 1) < 0)
            {
                return CXCursor{};
            }
            CXCursor found{};
            bool     resolved = false;
            for_each_child(
                call,
                [&](const CXCursor& kid)
                {
                    if (resolved)
                    {
                        return; // 已定论（找到即停）
                    }
                    const CXCursor inner = unwrap_expr(kid);
                    if (cg::clang::kind(inner) != CXCursor_MemberRefExpr)
                    {
                        return;
                    }
                    const CXCursor member = cg::clang::referenced(inner);
                    if (cg::clang::is_null(member)
                        || cg::clang::kind(member) != CXCursor_CXXMethod
                        || cg::clang::spelling(member)
                               != cg::clang::spelling(fn))
                    {
                        return;
                    }
                    const std::vector<CXCursor> member_kids =
                        direct_children(inner);
                    if (member_kids.empty())
                    {
                        resolved = true; // 隐式 this：无对象可寻址（结果空）
                        return;
                    }
                    found = unwrap_expr(member_kids.front());
                    resolved = true;
                });
            return found;
        }

        auto WalkerResolve::iid_locked_call_result(const CXCursor& call)
            -> CXCursor
        {
            const CXCursor ref = cg::clang::referenced(call);
            if (cg::clang::is_null(ref)
                || cg::clang::kind(ref) != CXCursor_CXXMethod)
            {
                return CXCursor{};
            }
            // 恰一个显式类型模板实参（TypeRef 子；成员模板调用的实
            // 参子可挂调用层或被调成员表达式层，两处合计恰一）。
            std::vector<CXCursor> kids = direct_children(call);
            std::vector<CXCursor> type_refs;
            collect_type_refs(call, type_refs);
            if (!kids.empty())
            {
                collect_type_refs(unwrap_expr(kids.front()), type_refs);
            }
            if (type_refs.size() != 1)
            {
                return CXCursor{};
            }
            const CXCursor iface = type_refs.front();
            const CXCursor iface_decl = cg::clang::referenced(iface);
            if (cg::clang::is_null(iface_decl) || is_invalid_cursor(iface_decl)
                || !cg::clang::is_record_kind(cg::clang::kind(iface_decl))
                || !has_pure_virtual_member(iface_decl))
            {
                return CXCursor{};
            }
            if (!cg::clang::result_is_pointer_or_reference(ref))
            {
                return CXCursor{};
            }
            const CXCursor ret = cg::clang::result_type_declaration(ref);
            if (cg::clang::is_null(ret) || is_invalid_cursor(ret)
                || !cg::clang::equal_cursors(
                    normalize_record_decl(ret),
                    normalize_record_decl(iface_decl)))
            {
                return CXCursor{};
            }
            for (std::size_t i = 1; i < kids.size(); ++i)
            {
                if (cg::clang::kind(kids[i]) == CXCursor_TypeRef)
                {
                    continue;
                }
                const CXCursor token = iid_token_template_record(kids[i]);
                if (cg::clang::is_null(token) || is_invalid_cursor(token))
                {
                    continue;
                }
                if (cg::clang::equal_cursors(
                        normalize_record_decl(token),
                        normalize_record_decl(iface_decl)))
                {
                    return iface_decl;
                }
            }
            return CXCursor{};
        }

        auto WalkerResolve::transparent_forwarder_param(const CXCursor& fn)
            -> std::optional<int>
        {
            const std::string key = cg::clang::usr(fn);
            if (key.empty())
            {
                return std::nullopt;
            }
            const auto cached = forwarder_cache_.find(key);
            if (cached != forwarder_cache_.end())
            {
                return cached->second;
            }
            std::optional<int> verdict;
            CXCursor           def = cg::clang::definition_of(fn);
            if (cg::clang::is_null(def))
            {
                // 隐式实例化的引用（模板特化实例 decl）无定义：上溯主模板
                // （标准库/项目助手的主模板定义在头文件内联可见），按主模板
                // 的 body 判据（形参序以主模板为准）。
                const CXCursor prim = cg::clang::specialized_template(fn);
                if (!cg::clang::is_null(prim))
                {
                    def = cg::clang::definition_of(prim);
                }
            }
            if (!cg::clang::is_null(def))
            {
                const std::vector<CXCursor> def_kids = direct_children(def);
                const CXCursor*             body = nullptr;
                for (const CXCursor& ch : def_kids)
                {
                    if (cg::clang::kind(ch) == CXCursor_CompoundStmt)
                    {
                        body = &ch;
                        break;
                    }
                }
                if (body != nullptr)
                {
                    verdict = forwarder_body_param(def, def_kids, *body);
                }
            }
            forwarder_cache_.emplace(key, verdict);
            return verdict;
        }

        auto WalkerResolve::identity_wrapper_operand(const CXCursor& e)
            -> CXCursor
        {
            const CXCursor cur = unwrap_expr(e);
            if (cg::clang::kind(cur) != CXCursor_CallExpr)
            {
                return e;
            }
            const CXCursor ref = cg::clang::referenced(cur);
            if (cg::clang::is_null(ref))
            {
                return e;
            }
            const CXCursorKind rk = cg::clang::kind(ref);
            if (rk != CXCursor_FunctionDecl && rk != CXCursor_FunctionTemplate
                && rk != CXCursor_CXXMethod)
            {
                return e;
            }
            const std::optional<int> fwd = transparent_forwarder_param(ref);
            if (!fwd.has_value())
            {
                return e;
            }
            CXCursor found{};
            bool     hit = false;
            int      seen = 0;
            for_each_child(
                cur,
                [&](const CXCursor& kid)
                {
                    if (hit)
                    {
                        return; // 已取到透明位实参（找到即停）
                    }
                    if (is_type_ref(kid))
                    {
                        return;
                    }
                    const CXCursor inner = unwrap_expr(kid);
                    const CXCursor kid_ref = cg::clang::referenced(inner);
                    if (!cg::clang::is_null(kid_ref))
                    {
                        const CXCursorKind kk = cg::clang::kind(kid_ref);
                        if (kk == CXCursor_FunctionDecl
                            || kk == CXCursor_FunctionTemplate
                            || kk == CXCursor_CXXMethod
                            || kk == CXCursor_Constructor
                            || kk == CXCursor_ConversionFunction)
                        {
                            return; // 被调用者引用，不是实参
                        }
                    }
                    if (seen == *fwd)
                    {
                        found = kid;
                        hit = true;
                        return;
                    }
                    ++seen;
                });
            return hit ? found : e;
        }

        auto WalkerResolve::constructor_is_explicit(const CXCursor& ctor)
            -> bool
        {
            if (const auto prefix = cg::clang::specifier_prefix_text(ctor);
                prefix.has_value())
            {
                return spelling_has_word(*prefix, "explicit");
            }
            const std::string pretty = cg::clang::pretty_printed_decl(ctor);
            return spelling_has_word(
                std::string_view{pretty}.substr(0, pretty.find('{')),
                "explicit");
        }

        auto WalkerResolve::constructor_binding_operand(
            const CXCursor& call,
            const CXCursor& ctor) -> CXCursor
        {
            if (cg::clang::kind(call) != CXCursor_CallExpr
                || cg::clang::is_null(ctor)
                || cg::clang::kind(ctor) != CXCursor_Constructor)
            {
                return {};
            }
            const std::vector<CXCursor> direct = direct_children(call);
            for (const CXCursor& kid : direct)
            {
                if (is_type_ref(kid))
                {
                    return {};
                }
            }
            if (cg::clang::arg_type_spellings(ctor).size() != 1)
            {
                return {};
            }
            const std::vector<CXCursor> args = ctor_arguments(call, ctor);
            if (args.size() != 1)
            {
                return {};
            }
            const CXCursor parent = cg::clang::semantic_parent(ctor);
            if (cg::clang::is_null(parent) || is_invalid_cursor(parent)
                || !cg::clang::is_record_kind(cg::clang::kind(parent)))
            {
                return {};
            }
            if (is_lambda_closure_type(cg::clang::spelling(parent)))
            {
                return args.front();
            }
            const CXCursorKind pk = cg::clang::kind(parent);
            if (pk != CXCursor_ClassDecl && pk != CXCursor_StructDecl)
            {
                return {};
            }
            const CXCursor prim = cg::clang::specialized_template(parent);
            if (cg::clang::is_null(prim) || is_invalid_cursor(prim)
                || !cg::clang::is_record_kind(cg::clang::kind(prim))
                || under_roots(norm(cg::clang::location(parent)), opt)
                || constructor_is_explicit(ctor))
            {
                return {};
            }
            return args.front();
        }

        auto WalkerResolve::dependent_identity_operand(const CXCursor& call)
            -> CXCursor
        {
            if (cg::clang::kind(call) != CXCursor_CallExpr
                || !cg::clang::is_null(cg::clang::referenced(call)))
            {
                return call;
            }
            CXCursor callee{};
            CXCursor arg{};
            bool     saw_callee = false;
            int      arg_count = 0;
            for_each_child(
                call,
                [&](const CXCursor& kid)
                {
                    if (is_type_ref(kid))
                    {
                        return;
                    }
                    if (!saw_callee)
                    {
                        saw_callee = true;
                        callee = kid;
                        return;
                    }
                    arg = kid;
                    ++arg_count;
                });
            if (!saw_callee || arg_count != 1)
            {
                return call;
            }
            callee = unwrap_expr(callee);
            if (cg::clang::kind(callee) != CXCursor_DeclRefExpr)
            {
                return call;
            }
            const CXCursor ref = cg::clang::referenced(callee);
            if (cg::clang::is_null(ref)
                || cg::clang::kind(ref) != CXCursor_OverloadedDeclRef)
            {
                return call;
            }
            if (std::ranges::find(
                    IDENTITY_FORWARD_NAMES,
                    cg::clang::spelling(ref))
                == std::end(IDENTITY_FORWARD_NAMES))
            {
                return call;
            }
            return arg;
        }

        auto WalkerResolve::peel_transparent_wrappers(
            const CXCursor& expr,
            const bool      strip_extra_casts,
            const bool      descend_member_chain,
            const int       max_depth) -> CXCursor
        {
            CXCursor cur =
                unwrap_expr(strip_extra_casts ? strip_casts(expr) : expr);
            for (int depth = 0; depth < max_depth; ++depth)
            {
                const CXCursor before = cur;
                CXCursor       wrapped = identity_wrapper_operand(cur);
                if (cg::clang::equal_cursors(wrapped, cur))
                {
                    wrapped = dependent_identity_operand(cur);
                }
                cur = unwrap_expr(wrapped);
                if (strip_extra_casts)
                {
                    cur = unwrap_expr(strip_casts(cur));
                }
                const CXCursorKind ck = cg::clang::kind(cur);
                if (ck == CXCursor_CallExpr)
                {
                    const CXCursor ref = cg::clang::referenced(cur);
                    if (!cg::clang::is_null(ref)
                        && cg::clang::kind(ref) == CXCursor_Constructor)
                    {
                        const CXCursor operand =
                            constructor_binding_operand(cur, ref);
                        if (!cg::clang::is_null(operand))
                        {
                            cur = operand;
                            continue;
                        }
                    }
                    else if (
                        !cg::clang::is_null(ref)
                        && cg::clang::kind(ref) == CXCursor_ConversionFunction)
                    {
                        const std::vector<CXCursor> kids = direct_children(cur);
                        if (!kids.empty())
                        {
                            cur = cg::clang::kind(kids.front())
                                              == CXCursor_MemberRefExpr
                                          && kids.size() > 1
                                      ? kids[1]
                                      : kids.front();
                            continue;
                        }
                    }
                }
                else if (
                    descend_member_chain
                    && (ck == CXCursor_MemberRefExpr
                        || ck == CXCursor_UnexposedExpr
                        || ck == CXCursor_ParenExpr))
                {
                    const std::vector<CXCursor> kids = direct_children(cur);
                    if (!kids.empty())
                    {
                        cur = kids.front();
                        continue;
                    }
                }
                if (cg::clang::equal_cursors(cur, before))
                {
                    break;
                }
            }
            return cur;
        }

        auto WalkerResolve::resolve_function_target(
            const CXCursor& ref,
            const bool      require_definition,
            const bool      allow_constructor,
            const CXCursor* call) -> ResolvedTarget
        {
            if (cg::clang::is_null(ref) || is_invalid_cursor(ref))
                return {};
            const CXCursor prim = cg::clang::primary_template_of(ref);
            const bool     no_prim =
                cg::clang::is_null(prim) || is_invalid_cursor(prim);
            const CXCursor folded = no_prim ? ref : prim;
            const auto base = specialization_own_definition(ref, prim, folded);
            if (cg::clang::is_null(base) || is_invalid_cursor(base))
                return {};
            const bool         own = !cg::clang::equal_cursors(base, folded);
            const CXCursorKind k = cg::clang::kind(base);
            if (k != CXCursor_FunctionDecl && k != CXCursor_CXXMethod
                && k != CXCursor_FunctionTemplate
                && !(allow_constructor && k == CXCursor_Constructor))
                return {};
            CXCursor def = cg::clang::definition_of(base);
            if ((cg::clang::is_null(def) || is_invalid_cursor(def))
                && k == CXCursor_FunctionTemplate)
            {
                for (const CXCursor& ch : direct_children(base))
                {
                    const CXCursorKind ck = cg::clang::kind(ch);
                    if (cg::clang::is_definition(ch)
                        && (ck == CXCursor_FunctionDecl
                            || ck == CXCursor_CXXMethod
                            || ck == CXCursor_Constructor))
                    {
                        def = ch;
                        break;
                    }
                }
            }
            const bool has_def =
                !cg::clang::is_null(def) && !is_invalid_cursor(def);
            const std::string def_file =
                has_def ? norm(cg::clang::location(def)) : std::string{};
            if (!def_file.empty())
            {
                if (!under_roots(def_file, opt))
                    return {};
            }
            else if (
                require_definition
                || !under_roots(norm(cg::clang::location(ref)), opt))
            {
                return {};
            }
            const std::string key = function_decl_key(base);
            std::string       inst_usr;
            if (!key.empty() && call != nullptr && !cg::clang::is_null(*call)
                && !own && k != CXCursor_Constructor)
                if (const auto inst = cg::clang::template_instance_of(*call))
                    inst_usr = inst->inst_usr;
            return {std::move(key), std::move(inst_usr)};
        }

        auto WalkerResolve::function_target_key(
            const CXCursor& expr,
            const bool      require_definition) -> std::string
        {
            // 实例化体的 lambda→函数指针隐式转换被显式化
            // （UnexposedExpr"operator T(*)(...)" > CallExpr > MemberRef >
            // … > LambdaExpr，实测；模板定义体里是裸
            // LambdaExpr，两种形态并存）。此外，传向界外类模板特化的隐式
            // 转换构造与移动语义折叠出的 lambda 闭包构造也会把实参垫在
            // CallExpr 之下；透明转发调用先归一为它的实参。宽度受限下探：
            // 只允许转换形态节点（转换 CallExpr/MemberRef/Paren/Unexposed）
            // 与上述构造绑定层垫在 LambdaExpr/取址/函数引用之上，别处不动
            // ——宁漏勿猜边界不变。
            CXCursor cur = peel_transparent_wrappers(expr, false, true, 6);
            if (cg::clang::kind(cur) == CXCursor_LambdaExpr)
            {
                return lambda_key_of(cg::clang::location(cur));
            }
            if (cg::clang::kind(cur) == CXCursor_UnaryOperator)
            {
                const std::vector<CXCursor>    kids = direct_children(cur);
                const std::vector<std::string> toks =
                    cg::clang::token_spellings(cur);
                if (toks.empty() || toks.front() != "&" || kids.empty())
                {
                    return {};
                }
                cur = unwrap_expr(kids.front());
            }
            if (cg::clang::kind(cur) != CXCursor_DeclRefExpr)
            {
                return {};
            }
            return resolve_function_target(
                       cg::clang::referenced(cur),
                       require_definition,
                       false,
                       nullptr)
                .first;
        }

        void WalkerResolve::address_of_evidence(
            const CXCursor& c,
            const Ctx&      ctx)
        {
            if (ctx.fn_key.empty())
            {
                return;
            }
            CXCursor target{};
            bool     found = false;
            for_each_child(
                c,
                [&](const CXCursor& kid)
                {
                    if (found || is_type_ref(kid))
                    {
                        return;
                    }
                    target = kid; // 首个非类型子（找到即停）
                    found = true;
                });
            if (cg::clang::is_null(target))
            {
                return;
            }
            target = unwrap_expr(target);
            const CXCursorKind tk = cg::clang::kind(target);
            if (tk != CXCursor_DeclRefExpr && tk != CXCursor_MemberRefExpr)
            {
                return;
            }
            const CXCursor     ref = cg::clang::referenced(target);
            const CXCursorKind rk = cg::clang::kind(ref);
            if (rk != CXCursor_CXXMethod && rk != CXCursor_FunctionDecl
                && rk != CXCursor_FunctionTemplate)
            {
                return; // VarDecl（&obj）/未知引用不采集
            }
            const std::vector<std::string> toks = cg::clang::token_spellings(c);
            if (toks.empty() || toks.front() != "&")
            {
                return;
            }
            const cg::clang::SourceLocation loc = cg::clang::location(c);
            const std::string               file = norm(loc);
            if (!under_roots(file, opt))
            {
                return;
            }
            TypeHintRec hint =
                make_hint(ctx.fn_key, std::string{address_taken_slot}, loc);
            hint.source = HintSource::AddressOfObject;
            hint.confidence = Confidence::High;
            hint.fallback_reason = "address_of_method";
            hint.related_key = function_decl_key(ref);
            emit_hint(std::move(hint));
        }

    } // namespace collect_detail

} // namespace cg::analysis
