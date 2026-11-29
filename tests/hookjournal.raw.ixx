module;
// 只为连接配置的打开旗标与原生语句接口里的连接指针类型：用例要绕开被测
// 接口直接再开一条连接改版本号、持写事务，再经拥有型预编译语句读回计数。
#include <sqlite3.h>

/**
 * @module cg.test.hookjournal.raw
 *
 * @brief 钩子库相关测试共用的裸连接与文件字节助手：绕开被测接口直接再开
 *        一条连接、跑一段语句、读一个整数、数库里叫某个名字的对象，以及
 *        整份读写一个文件。
 *
 * @internal
 * 钩子库接口的测试程序与"启动器加工进程"的测试程序都要这几样，所以单独成
 * 一个单元、编进两个测试程序；后者经它的沙盒夹具
 * （cg.test.hook.lookup.sandbox）再导出后使用。只依赖数据库层的拥有型预编
 * 译语句与第三方连接类。
 */
export module cg.test.hookjournal.raw;

import std;
import cg.db.native;
import sqlpp23.sqlite3;

export namespace cg::test::hookjournal_raw
{

    namespace dbn = cg::db;
    namespace fs = std::filesystem;

    /** @brief 用第三方连接类直接再开一条连接（绕开被测接口改库）。 */
    [[nodiscard]]
    inline auto open_raw(const std::string& path) -> sqlpp::sqlite3::connection
    {
        sqlpp::sqlite3::connection_config config;
        config.path_to_database = path;
        config.flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;
        return sqlpp::sqlite3::connection{config};
    }

    /** @brief 在一条连接上跑一段不含参数的语句文本。 */
    inline auto run_raw(sqlpp::sqlite3::connection& db, std::string_view sql)
        -> void
    {
        static_cast<void>(db(sql));
    }

    /** @brief 在一条连接上读一个整数；没有行带回 -1。 */
    [[nodiscard]]
    inline auto raw_int(sqlite3* db, const char* sql) -> std::int64_t
    {
        auto statement = dbn::NativeStatement::prepare(db, sql);
        if (!statement)
        {
            return -1;
        }
        const dbn::StepOutcome outcome = statement->step();
        if (!outcome.has_row())
        {
            return -1;
        }
        return statement->column_int64(0);
    }

    /** @brief sqlite_master 里叫这个名字的对象有几个。 */
    [[nodiscard]]
    inline auto named_objects(sqlite3* db, const char* name) -> std::int64_t
    {
        const std::string sql = std::format(
            "SELECT count(*) FROM sqlite_master WHERE name='{}'",
            name);
        return raw_int(db, sql.c_str());
    }

    /** @brief 读回一个文件的全部字节。 */
    [[nodiscard]]
    inline auto read_bytes(const std::string& path) -> std::string
    {
        std::ifstream in{fs::path{path}, std::ios::binary};
        return {std::istreambuf_iterator<char>{in}, {}};
    }

    /** @brief 把一段字节写成文件（覆盖）。 */
    inline auto write_bytes(const std::string& path, std::string_view bytes)
        -> void
    {
        std::ofstream out{fs::path{path}, std::ios::binary | std::ios::trunc};
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }

} // namespace cg::test::hookjournal_raw
