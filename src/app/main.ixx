/**
 * @module app.main
 *
 * @brief 可执行入口点：通往完整 CLI（cg.cli）的薄蹦床。
 *
 * 全部参数解析、输出与退出码都住在 cg.cli 里。
 */
export module app.main;

import std;
import cg.cli;
import cg.util.crashdump;

// 入口写在模块单元里，但 main 必须属于全局模块。
extern "C++" int main(int argc, char* const* argv)
{
    // 崩溃转储防护先于一切 ccg 初始化挂上（仅当 CCG_CRASH_DUMP_DIR
    // 有值时它才武装回调；POSIX 上为空操作）。
    cg::util::crashdump::install_from_env();
    return cg::cli::run_main(argc, argv);
}
