/**
 * @module cg.db
 *
 * @brief 存储层的主接口：存储层的全部能力经此伞模块可达。
 *
 * @internal
 * 伞下为小模块划分：cg.db.tables（sqlpp23 表模型，不经本伞再导出，用到
 * 表模型名字的单元自己导入）、cg.db.schema（DDL 文本、kind/type 字典、
 * 行类型）、cg.db.typeset（类型集字节块的编解码与文本形态）、
 * cg.db.store（GraphStore：连接、字符串驻留、upsert、清除、事务；现为聚合
 * 壳加十二个子单元，文件是 src/db/db.store.*.ixx：门面在壳单元 cg.db.store，
 * 链头 GraphStoreBase 在 cg.db.store.base，文件、符号、类型线索、未解析调用、
 * 分析载荷、回调事实、贡献登记、旁路缓存、租约（含协调事件）九个能力层依次
 * 继承、各占一个单元，预编译语句表 cg.db.store.statements 与私有实现结构
 * cg.db.store.core 是细节层单元）、
 * cg.db.query（分层查找、边聚合、统计）。共享值类型放在
 * cg.db.schema，另两个模块按点分名导入。
 */
export module cg.db;

export import cg.db.schema;
export import cg.db.typeset;
export import cg.db.store;
export import cg.db.query;
