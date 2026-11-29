#!/usr/bin/env python3
"""搜索前钩子"启动器加工进程"的脚本闸门：正则查询的脱离、补送与回退。

受限正则路径在负载带工具调用编号时由启动器派工作进程去查：启动器把请求
（模式原文、路径过滤串）写进钩子库（主库旁边那个可以随时丢弃的
ccg-hook.db）的正则查询记录表，派工作进程，自己最多等一段时限；按时结
束就认领、注入，超时就静默返回，由搜索后钩子读到记录后补送。本闸门用
被测的 ccg.exe 跑真实的钩子流程；要手工往记录表写行的用例才用 Python
自带的 sqlite3 模块造行（表结构与结构版本号按 ccg 的建库文本来），端到
端脚本里那一段只跑纯命令行的流程。不往生产路径里加新的测试入口：造现
场只靠负载、环境变量、既有的假工作进程注入缝和本脚本自己起的子进程。

公共件（沙盒、现场索引、跑钩子、读写钩子库、取已退出的进程号）从同目
录的 hook_journal.py 借用：脚本开在隔离模式下，所以这里显式把自己的目
录插进模块搜索路径再导入。

用法（由登记它的 cmake 闸门脚本调起，或手工运行）：
  python -I hook_lookup.py <子命令> <ccg.exe> <仓库根> <工作目录> [...]

子命令：
  all               跑下面全部用例
  case <用例名>...  只跑点名的用例（名字见 CASES）

用例（每个用例先在沙盒里现场索引夹具；索引失败是闸门失败，不是跳过）：
  detach_deliver_consume  脱离、补送、用掉：同一编号的全程
  failure_event           工具失败事件上的补送
  on_time_claim           按时结束：启动器自己认领注入
  switch_off              关闭开关回原地查询，不建钩子库
  no_tool_use_id          没有工具调用编号回原地查询，不建钩子库
  worker_cannot_start     工作进程没起来回原地查询
  crash_discards_ticket   工作进程崩溃：启动器删票
  late_record_bytes       晚到的记录与原地查询逐字节相同（含汉字、引号、
                          换行的模式）
  dead_worker_ticket      票里是已退出的进程号：立刻放弃
  ticket_without_pid      票里没有进程号：限量轮询到上限
  post_wait_one_ms        等待上限一毫秒：工作进程活着也立刻丢弃
  claim_exactly_once      两个搜索后钩子同时起，信封合计恰好一个
  busy_journal            钩子库被占：写不出票，回原地查询
  newer_schema            结构版本号比自己大：读写两条路径都不动文件
  corrupt_file            文件损坏：两边都不动文件，启动器回原地查询
  worker_budget           工作进程的预算确实交下去了
  aging_boundaries        两条老化的边界
  manifest_vs_install     插件清单与安装结果对照

退出码：0 全部通过；1 有失败（工作目录留着供查看）；2 用法或环境错误。
"""
import json
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import hook_journal as hj  # noqa: E402（隔离模式下要先补模块搜索路径）

check = hj.check
GateFailure = hj.GateFailure

MANIFEST_REL = "publish/.claude/plugin/hooks/hooks.json"

# 环境变量名：关闭开关、启动器等待上限、搜索后等待上限、工作进程总预
# 算、假工作进程注入缝。
WORKER = "CCG_PRETOOLUSE_LOOKUP_WORKER"
WAIT = "CCG_HOOK_LOOKUP_WAIT_MS"
POST_WAIT = "CCG_HOOK_LOOKUP_POST_WAIT_MS"
BUDGET = "CCG_HOOK_LOOKUP_WORKER_BUDGET_MS"
FAKE = "CCG_HOOK_TEST_LOOKUP_WORKER"

# 启动器把等待上限放大到这个值（毫秒）：小库上的窄正则一定按时结束。
WIDE_WAIT_MS = "5000"
# 搜索后钩子的等待上限放大到这个值：脱离出去的工作进程来得及落记录。
WIDE_POST_WAIT_MS = "3000"
# 断言"立刻返回"时的墙钟上界（毫秒）：留足进程启动与收尾。
INSTANT_MS = 1500

# 唯一命中 shape::Circle::radius 的模式，以及它注入的首个 ASCII 片段。
UNIQUE_PATTERN = "rad\\w\\w\\w"
HIT_FRAGMENT = "shape::Circle::radius("

# 启动器超时脱离时留在标准错误上的那一行诊断。
DETACHED_DIAGNOSTIC = b"detached; a later hook delivers the result"

# 含汉字、双引号、单引号、换行的模式：尾巴与唯一命中的模式相同、注释组里
# 的字节原样进引擎，所以命中同一个名字。
CJK_PATTERN = 'rad(?#注"释\'\n)\\w\\w\\w'

# 假工作进程注入缝留下的进程号（启动器单元里的常量）。
FAKE_WORKER_PID = 2_000_000_000

# 记录表的整段文本、票与记录的存活期（毫秒），与钩子库的动作层一致。
LOOKUP_DDL = """
CREATE TABLE IF NOT EXISTS lookup_result (
    key TEXT PRIMARY KEY, pattern TEXT NOT NULL,
    path_filter TEXT NOT NULL DEFAULT '', written_ms INTEGER NOT NULL,
    worker_pid INTEGER, state INTEGER NOT NULL DEFAULT 0,
    text TEXT, ready_ms INTEGER, claimed_ms INTEGER, claimant TEXT);
CREATE INDEX IF NOT EXISTS lookup_result_state
    ON lookup_result(state, written_ms);
"""
TICKET_KEEP_MS = 600_000
# 手工写的就绪记录的文本与认领者记号（记号的形状照 ccg 的写法）。
READY_TEXT = "[ccg] gate ready record"
CLAIMANT = "pid:4:t0:n0"

# 规格表的期望：事件名 ->（蹦床脚本词干、匹配器或 None、超时秒、文案）。
EXPECTED_ENTRIES = {
    "PostToolUse": ("ccg-posttooluse",
                    "Edit|Write|MultiEdit|Update|Grep|Bash|PowerShell|Search",
                    10, "ccg: 正在处理代码图..."),
    "PostToolUseFailure": ("ccg-posttooluse", "Grep|Bash|PowerShell|Search",
                           10, "ccg: 正在处理代码图..."),
    "SessionStart": ("ccg-sessionstart", None, 15,
                     "ccg: 正在读取代码数据库状态..."),
    "UserPromptSubmit": ("ccg-userpromptsubmit", None, 8,
                         "ccg: 正在汇总索引结论..."),
    "PreToolUse": ("ccg-pretooluse", "Grep|Bash|PowerShell|Search|Read|Glob",
                   10, "ccg: 正在查代码图..."),
}


class LookupSandbox(hj.Sandbox):
    """钩子库闸门的沙盒，另外把宿主环境里与本闸门有关的开关和时限清
    掉：启动器开关、三个时限、工作进程预算的两个分量、假工作进程注入
    缝、两个正则开关。用例要的取值由自己给。"""

    HOST_RESIDUE = (
        WORKER, WAIT, POST_WAIT, BUDGET, "CCG_HOOK_LOOKUP_POLL_MS", FAKE,
        "CCG_HOOK_TOTAL_BUDGET_MS", "CCG_HOOK_POST_RESERVE_MS",
        "CCG_PRETOOLUSE_REGEX", "CCG_PRETOOLUSE_REGEX_PARTIAL")

    def env(self, extra=None):
        env = super().env()
        for key in self.HOST_RESIDUE:
            env.pop(key, None)
        if extra:
            env.update(extra)
        return env


# ---------------------------------------------------------------- 负载与跑钩子


def pre_payload(key, pattern):
    """搜索前钩子的负载（Grep 载体）；key 为 None 时不带工具调用编号。"""
    payload = {"hook_event_name": "PreToolUse", "tool_name": "Grep",
               "session_id": "lookup-gate",
               "tool_input": {"pattern": pattern, "output_mode": "content"}}
    if key is not None:
        payload["tool_use_id"] = key
    return payload


def post_payload(key, event="PostToolUse", tool="Grep"):
    """搜索后钩子的负载：编辑流程要的 tool_input 这里没有，记录分支只读
    事件名、工具名与工具调用编号。"""
    return {"hook_event_name": event, "tool_name": tool,
            "session_id": "lookup-gate", "tool_use_id": key}


def pre(box, ccg, key, pattern, extra=None):
    """跑一次搜索前钩子（正则路径显式开启）。"""
    env = {"CCG_PRETOOLUSE_REGEX": "1"}
    if extra:
        env.update(extra)
    return box.run_hook(ccg, "pretooluse", pre_payload(key, pattern), env)


def post(box, ccg, key, event="PostToolUse", extra=None, tool="Grep"):
    """跑一次搜索后钩子。"""
    return box.run_hook(ccg, "posttooluse", post_payload(key, event, tool),
                        extra)


def expect_hit(raw, label, event=None):
    """标准输出里恰好一个信封，注入文本里是唯一命中的五行块；返回注入
    文本。"""
    text = hj.one_envelope(raw, label, event)
    check(HIT_FRAGMENT in text,
          "%s: the five-line block of %s is missing:\n%s"
          % (label, HIT_FRAGMENT, text))
    return text


def expect_detached(rc, out, err, label):
    """启动器超时脱离的出口：退出码 0、零输出、标准错误留一行诊断。"""
    hj.expect_silent(rc, out, err, label)
    check(DETACHED_DIAGNOSTIC in err,
          "%s: the detach diagnostic is missing from stderr:\n%s"
          % (label, hj.clipped(err)))


def expect_nothing_to_deliver(box, ccg, key, label):
    """搜索后钩子对一个已经没有记录的编号：静默。"""
    rc, out, err, _ = post(box, ccg, key, extra={POST_WAIT: WIDE_POST_WAIT_MS})
    hj.expect_silent(rc, out, err, label)


def launch_under_one_ms(box, ccg, key, pattern, label):
    """等待上限钉成一毫秒的启动器，按协议允许的两种结局核对，返回结局名。

    脱离（"detached"）：零输出，标准错误留一行脱离诊断，钩子库里留着这个
    编号的票或记录，等搜索后钩子补送。按时认领（"on_time"）：工作进程是一
    个完整的 ccg 进程，正常远不止一毫秒；但启动器从派生到开始等待之间偶
    尔被拖住几十毫秒（机器忙时），工作进程先跑完退出了，启动器一等就是
    "已退出"，走协议里的按时路径当场认领注入——整份标准输出与关闭开关原
    地查询的逐字节相同、标准错误为空、钩子库里零行。两条路的文本同出一
    处、认领是同一条只影响一行的更新语句，所以哪条路都不会让同一条记录
    注入两次。
    """
    rc, out, err, _ = pre(box, ccg, key, pattern, {WAIT: "1"})
    check(rc == 0, "%s: exit code %d, stderr:\n%s"
          % (label, rc, hj.clipped(err)))
    if DETACHED_DIAGNOSTIC in err:
        hj.expect_silent(rc, out, err, label)
        keys = row_keys(box)
        check(key in keys,
              "%s: detached, but the hook database holds no ticket or record "
              "for %r: %r" % (label, key, keys))
        outcome = "detached"
    else:
        expect_hit(out, "%s (on-time claim)" % label, "PreToolUse")
        check(err.strip() == b"",
              "%s (on-time claim): expected empty stderr, saw:\n%s"
              % (label, hj.clipped(err)))
        check(row_keys(box) == [],
              "%s (on-time claim): rows left: %r" % (label, row_keys(box)))
        rc, inplace, err, _ = pre(box, ccg, key, pattern, {WORKER: "0"})
        check(rc == 0, "%s: in-place reference: exit code %d, stderr:\n%s"
              % (label, rc, hj.clipped(err)))
        check(out == inplace,
              "%s (on-time claim): the whole stdout differs from the in-place "
              "answer:\n%r\n%r" % (label, out, inplace))
        outcome = "on_time"
    # 哪条路被走到了打一行：按时认领只偶尔出现，看日志才知道这一轮核对了哪一支。
    print("   launcher outcome for %s: %s" % (key, outcome))
    return outcome


# ---------------------------------------------------------------- 记录表


def lookup_rows(box, where="", params=()):
    """记录表里的行（字典清单）；库文件或表不在时为空清单。where 是不带
    前导空格的条件子句（如 "WHERE key = ?"）。"""
    if not os.path.isfile(box.hook_db()):
        return []
    con = hj.open_hook_db(box.hook_db())
    try:
        present = con.execute(
            "SELECT 1 FROM sqlite_master WHERE type = 'table' "
            "AND name = 'lookup_result'").fetchone()
        if present is None:
            return []
        cur = con.execute(
            "SELECT key, pattern, path_filter, worker_pid, state, text, "
            "written_ms, claimed_ms, claimant FROM lookup_result " + where,
            params)
        names = [d[0] for d in cur.description]
        return [dict(zip(names, row)) for row in cur.fetchall()]
    finally:
        con.close()


def row_keys(box):
    """记录表里现有的键（排序后的清单）。"""
    return sorted(row["key"] for row in lookup_rows(box))


def create_lookup_db(box):
    """建一个带记录表的钩子库：三张摘要表按 ccg 的建库文本，记录表按启
    动器写路径的做法补建。"""
    hj.create_hook_db(box.hook_db())
    con = hj.open_hook_db(box.hook_db())
    try:
        con.executescript(LOOKUP_DDL)
    finally:
        con.close()


def put_row(box, key, written_ms, state=0, worker_pid=None, text=None,
            claimed_ms=None, claimant=None, pattern=UNIQUE_PATTERN):
    """手工往记录表里写一行。"""
    con = hj.open_hook_db(box.hook_db())
    try:
        con.execute(
            "INSERT INTO lookup_result(key, pattern, path_filter, "
            "written_ms, worker_pid, state, text, ready_ms, claimed_ms, "
            "claimant) VALUES (?, ?, '', ?, ?, ?, ?, ?, ?, ?)",
            (key, pattern, written_ms, worker_pid, state, text,
             written_ms if state >= 1 else None, claimed_ms, claimant))
    finally:
        con.close()


def wait_for_row(box, key, want_state, limit_s=15):
    """轮询到某个键的行达到期望的状态；want_state 为 None 表示等到这一行
    消失。返回那一刻的行（消失时为空清单）。"""
    deadline = time.time() + limit_s
    rows = []
    while time.time() < deadline:
        rows = lookup_rows(box, "WHERE key = ?", (key,))
        if want_state is None and not rows:
            return rows
        if want_state is not None and rows and rows[0]["state"] == want_state:
            return rows
        time.sleep(0.05)
    raise GateFailure(
        "row %r never reached state %r within %s s, last seen: %r"
        % (key, want_state, limit_s, rows))


# ---------------------------------------------------------------- 用例


def case_detach_deliver_consume(box, ccg, repo):
    """脱离、补送、用掉：等待上限一毫秒的启动器有两种合法结局（见
    launch_under_one_ms）。脱离时搜索后钩子认领晚到的记录并注入一次，之
    后同一编号再来一次是静默的；按时认领时启动器已经注入过、删了行，搜
    索后钩子直接静默。两种结局库里都零行。"""
    key = "gate_detach"
    outcome = launch_under_one_ms(box, ccg, key, UNIQUE_PATTERN,
                                  "detached launcher")
    rc, out, err, _ = post(box, ccg, key, extra={POST_WAIT: WIDE_POST_WAIT_MS})
    check(rc == 0, "delivery: exit code %d, stderr:\n%s"
          % (rc, hj.clipped(err)))
    if outcome == "detached":
        expect_hit(out, "delivered record", "PostToolUse")
        expect_nothing_to_deliver(box, ccg, key, "consumed record")
    else:
        hj.expect_silent(rc, out, err, "nothing left after an on-time claim")
    check(row_keys(box) == [], "rows left after the delivery: %r"
          % row_keys(box))


def case_failure_event(box, ccg, repo):
    """工具失败事件上的补送：信封的事件名照负载里的拼写。启动器等待上限
    一毫秒，两种合法结局；按时认领那一次的信封事件名是搜索前的，工具失
    败事件上的补送只在脱离的结局里出现，另一种结局里搜索后钩子静默。"""
    key = "gate_fail"
    outcome = launch_under_one_ms(box, ccg, key, UNIQUE_PATTERN,
                                  "launcher before a failed tool call")
    rc, out, err, _ = post(box, ccg, key, event="PostToolUseFailure",
                           extra={POST_WAIT: WIDE_POST_WAIT_MS})
    check(rc == 0, "failure delivery: exit code %d, stderr:\n%s"
          % (rc, hj.clipped(err)))
    if outcome == "detached":
        expect_hit(out, "delivered record on the failure event",
                   "PostToolUseFailure")
    else:
        hj.expect_silent(rc, out, err,
                         "nothing left on the failure event after an on-time "
                         "claim")
    check(row_keys(box) == [], "rows left after the failure delivery: %r"
          % row_keys(box))


def case_on_time_claim(box, ccg, repo):
    """按时结束：启动器自己认领、注入（信封事件名是搜索前），删行；之后
    的搜索后钩子没有东西可送。"""
    key = "gate_ontime"
    rc, out, err, _ = pre(box, ccg, key, UNIQUE_PATTERN, {WAIT: WIDE_WAIT_MS})
    check(rc == 0, "on-time launcher: exit code %d, stderr:\n%s"
          % (rc, hj.clipped(err)))
    expect_hit(out, "on-time claim", "PreToolUse")
    check(b"detached" not in err,
          "on-time launcher: unexpected detach diagnostic:\n%s"
          % hj.clipped(err))
    check(row_keys(box) == [], "rows left after an on-time claim: %r"
          % row_keys(box))
    expect_nothing_to_deliver(box, ccg, key, "nothing after an on-time claim")


def case_switch_off(box, ccg, repo):
    """关闭开关回原地查询：带编号也原地注入，钩子库文件不被建出。"""
    rc, out, err, _ = pre(box, ccg, "gate_off", UNIQUE_PATTERN,
                          {WORKER: "0"})
    check(rc == 0, "switch off: exit code %d, stderr:\n%s"
          % (rc, hj.clipped(err)))
    expect_hit(out, "switched off answers in place", "PreToolUse")
    check(not os.path.exists(box.hook_db()),
          "switch off: the hook database was created at %s" % box.hook_db())


def case_no_tool_use_id(box, ccg, repo):
    """没有工具调用编号回原地查询：钩子库文件不被建出。"""
    rc, out, err, _ = pre(box, ccg, None, UNIQUE_PATTERN)
    check(rc == 0, "no tool call id: exit code %d, stderr:\n%s"
          % (rc, hj.clipped(err)))
    expect_hit(out, "a payload without a tool call id answers in place",
               "PreToolUse")
    check(not os.path.exists(box.hook_db()),
          "no tool call id: the hook database was created at %s"
          % box.hook_db())


def case_worker_cannot_start(box, ccg, repo):
    """工作进程没起来回原地查询：键里带双引号时派生原语拒收参数，启动器
    删票、原地注入。"""
    rc, out, err, _ = pre(box, ccg, 'gate_"nostart', UNIQUE_PATTERN,
                          {WAIT: WIDE_WAIT_MS})
    check(rc == 0, "worker cannot start: exit code %d, stderr:\n%s"
          % (rc, hj.clipped(err)))
    expect_hit(out, "a worker that cannot start falls back in place",
               "PreToolUse")
    check(row_keys(box) == [], "rows left after a failed spawn: %r"
          % row_keys(box))


def case_crash_discards_ticket(box, ccg, repo):
    """工作进程按时结束但退出码非零（崩溃）：启动器删票、走静默出口；之
    后的搜索后钩子没有东西可送。"""
    rc, out, err, _ = pre(box, ccg, "gate_crash", UNIQUE_PATTERN,
                          {FAKE: "crash"})
    hj.expect_silent(rc, out, err, "crashed worker")
    check(row_keys(box) == [], "rows left after a crashed worker: %r"
          % row_keys(box))
    expect_nothing_to_deliver(box, ccg, "gate_crash",
                              "nothing to deliver after a crash")


def case_late_record_bytes(box, ccg, repo):
    """晚到的记录逐字节同原地：同一模式脱离后由搜索后钩子补送一次，再
    用关闭开关原地跑一次，两份注入文本逐字节相同，整份标准输出只差信
    封里的事件名那一段。第二个模式的注释组里有汉字、双引号、单引号与换
    行：请求走票、不走工作进程的命令行，模式经票、数据库、工作进程回来
    逐字节不变（变了就命中不了，文本会是空的）。启动器等待上限一毫秒、
    两种合法结局：按时认领那一次的整份标准输出已在公共函数里与原地查询
    逐字节比过，这里只核对记录已用掉。"""
    for name, pattern in (("plain", UNIQUE_PATTERN), ("cjk", CJK_PATTERN)):
        key = "gate_bytes_" + name
        outcome = launch_under_one_ms(box, ccg, key, pattern,
                                      "launcher of the %s pattern" % name)
        if outcome == "detached":
            rc, late, err, _ = post(box, ccg, key,
                                    extra={POST_WAIT: WIDE_POST_WAIT_MS})
            check(rc == 0, "%s delivery: exit code %d, stderr:\n%s"
                  % (name, rc, hj.clipped(err)))
            late_text = expect_hit(late, "%s: delivered record" % name,
                                   "PostToolUse")
            rc, inplace, err, _ = pre(box, ccg, key, pattern, {WORKER: "0"})
            check(rc == 0, "%s in place: exit code %d, stderr:\n%s"
                  % (name, rc, hj.clipped(err)))
            in_text = expect_hit(inplace, "%s: in-place answer" % name,
                                 "PreToolUse")
            check(late_text == in_text,
                  "%s: the late record differs from the in-place answer:\n"
                  "%r\n%r" % (name, late_text, in_text))
            check(late.replace(b'"PostToolUse"', b'"PreToolUse"') == inplace,
                  "%s: the whole stdout differs beyond the event name:\n%r\n%r"
                  % (name, late, inplace))
        else:
            expect_nothing_to_deliver(box, ccg, key,
                                      "%s: nothing left after an on-time claim"
                                      % name)
    check(row_keys(box) == [], "rows left after the byte comparison: %r"
          % row_keys(box))


def case_dead_worker_ticket(box, ccg, repo):
    """工作进程崩溃之后立刻放弃：票里是已退出的进程号、没有记录，搜索后
    钩子看一眼就删票返回，远低于等待上限。另用假工作进程注入缝留下同形
    态的票再验一次，并核对启动器确实把进程号补写进了票。"""
    create_lookup_db(box)
    put_row(box, "gate_dead", hj.now_ms(), worker_pid=hj.dead_pid())
    rc, out, err, ms = post(box, ccg, "gate_dead",
                            extra={POST_WAIT: WIDE_POST_WAIT_MS})
    hj.expect_silent(rc, out, err, "ticket of a dead worker")
    check(ms < INSTANT_MS,
          "ticket of a dead worker: %d ms, expected an immediate return"
          % ms)
    check(row_keys(box) == [], "rows left after the dead worker: %r"
          % row_keys(box))
    rc, out, err, _ = pre(box, ccg, "gate_dead_seam", UNIQUE_PATTERN,
                          {FAKE: "late"})
    expect_detached(rc, out, err, "fake late worker")
    rows = lookup_rows(box)
    check(len(rows) == 1 and rows[0]["key"] == "gate_dead_seam"
          and rows[0]["state"] == 0
          and rows[0]["worker_pid"] == FAKE_WORKER_PID,
          "fake late worker: expected one ticket carrying the fake pid, "
          "saw %r" % (rows,))
    rc, out, err, ms = post(box, ccg, "gate_dead_seam",
                            extra={POST_WAIT: WIDE_POST_WAIT_MS})
    hj.expect_silent(rc, out, err, "ticket of the fake dead worker")
    check(ms < INSTANT_MS,
          "ticket of the fake dead worker: %d ms, expected an immediate "
          "return" % ms)
    check(row_keys(box) == [], "rows left after the fake dead worker: %r"
          % row_keys(box))


def case_ticket_without_pid(box, ccg, repo):
    """票里没有进程号（启动器死在补写之前）：限量轮询，到上限删票；用时
    不低于上限。"""
    create_lookup_db(box)
    put_row(box, "gate_nopid", hj.now_ms())
    rc, out, err, ms = post(box, ccg, "gate_nopid", extra={POST_WAIT: "200"})
    hj.expect_silent(rc, out, err, "ticket without a pid")
    check(200 <= ms < 5000,
          "ticket without a pid: %d ms, expected at least the 200 ms cap"
          % ms)
    check(row_keys(box) == [], "rows left after the capped wait: %r"
          % row_keys(box))


def case_post_wait_one_ms(box, ccg, repo):
    """等待上限一毫秒：票里的工作进程还活着（就是本进程）、永远不落记
    录，搜索后钩子立刻删票返回。"""
    create_lookup_db(box)
    put_row(box, "gate_onems", hj.now_ms(), worker_pid=os.getpid())
    rc, out, err, ms = post(box, ccg, "gate_onems", extra={POST_WAIT: "1"})
    hj.expect_silent(rc, out, err, "one millisecond cap")
    check(ms < INSTANT_MS, "one millisecond cap: %d ms, expected an "
                           "immediate return" % ms)
    check(row_keys(box) == [], "rows left after the one millisecond cap: %r"
          % row_keys(box))


def case_claim_exactly_once(box, ccg, repo):
    """认领恰好一次：就绪的记录，两个搜索后钩子同时起，两份输出里信封
    合计恰好一个，注入的就是记录的文本；库里零行。"""
    create_lookup_db(box)
    put_row(box, "gate_once", hj.now_ms(), state=1, text=READY_TEXT)
    procs = [box.start_hook(ccg, "posttooluse") for _ in range(2)]
    # 钩子读空标准输入是它的第一步：先让两个进程都走到那一步堵着，再一
    # 气关掉它们的标准输入。
    time.sleep(0.3)
    for proc in procs:
        hj.feed(proc, hj.payload_bytes(post_payload("gate_once")))
    total = 0
    texts = []
    for index, proc in enumerate(procs):
        out, err = proc.communicate(timeout=90)
        check(proc.returncode == 0,
              "claim race: process %d exited %d, stderr:\n%s"
              % (index, proc.returncode, hj.clipped(err)))
        found = hj.envelopes(out)
        total += len(found)
        texts.extend(hj.context_of(e) for e in found)
    check(total == 1, "claim race: expected exactly one envelope across the "
                      "two outputs, saw %d" % total)
    check(texts == [READY_TEXT], "claim race: the envelope must carry the "
                                 "record text, saw %r" % (texts,))
    check(row_keys(box) == [], "claim race: rows left: %r" % row_keys(box))


def case_busy_journal(box, ccg, repo):
    """钩子库被占（本进程在它上面开着写事务不放）：启动器写不出票，回原
    地查询并注入；用时不低于忙等待；放开锁之后库里零行。"""
    create_lookup_db(box)
    con = hj.open_hook_db(box.hook_db())
    try:
        con.execute("BEGIN IMMEDIATE")
        rc, out, err, ms = pre(box, ccg, "gate_busy", UNIQUE_PATTERN,
                               {WAIT: WIDE_WAIT_MS})
    finally:
        con.execute("ROLLBACK")
        con.close()
    check(rc == 0, "busy journal: exit code %d, stderr:\n%s"
          % (rc, hj.clipped(err)))
    expect_hit(out, "busy journal falls back in place", "PreToolUse")
    check(ms >= hj.BUSY_TIMEOUT_MS,
          "busy journal: %d ms, expected at least the busy timeout" % ms)
    check(row_keys(box) == [], "busy journal: rows left: %r" % row_keys(box))


def case_newer_schema(box, ccg, repo):
    """结构版本号比自己大：启动器回原地查询，搜索后钩子直接返回，前后
    文件哈希不变。"""
    create_lookup_db(box)
    con = hj.open_hook_db(box.hook_db())
    try:
        con.execute("PRAGMA user_version = 99")
    finally:
        con.close()
    before = hj.file_hash(box.hook_db())
    rc, out, err, _ = pre(box, ccg, "gate_newer", UNIQUE_PATTERN,
                          {WAIT: WIDE_WAIT_MS})
    check(rc == 0, "newer schema (launcher): exit code %d, stderr:\n%s"
          % (rc, hj.clipped(err)))
    expect_hit(out, "newer schema falls back in place", "PreToolUse")
    expect_nothing_to_deliver(box, ccg, "gate_newer", "newer schema (delivery)")
    check(hj.file_hash(box.hook_db()) == before,
          "newer schema: the hook database file changed")


def case_corrupt_file(box, ccg, repo):
    """文件损坏：启动器与搜索后钩子都不删库——启动器按"票写不出"回原地
    查询，搜索后钩子直接返回，前后文件哈希不变。"""
    os.makedirs(os.path.dirname(box.hook_db()), exist_ok=True)
    with open(box.hook_db(), "wb") as handle:
        handle.write(bytes(range(256)) * 256)
    before = hj.file_hash(box.hook_db())
    rc, out, err, _ = pre(box, ccg, "gate_corrupt", UNIQUE_PATTERN,
                          {WAIT: WIDE_WAIT_MS})
    check(rc == 0, "corrupt file (launcher): exit code %d, stderr:\n%s"
          % (rc, hj.clipped(err)))
    expect_hit(out, "corrupt file falls back in place", "PreToolUse")
    expect_nothing_to_deliver(box, ccg, "gate_corrupt",
                              "corrupt file (delivery)")
    check(hj.file_hash(box.hook_db()) == before,
          "corrupt file: the hook database file changed")


def case_worker_budget(box, ccg, repo):
    """工作进程的预算确实交下去了：默认预算下工作进程把记录落进库里——
    启动器等待上限一毫秒、两种合法结局：脱离时记录留在库里由闸门读出；
    按时认领时启动器当场注入的就是它（整份标准输出与原地查询逐字节相
    同、库里零行）。总预算压到 600 毫秒时放弃线是负的，工作进程一进查询
    就放弃、票被删、没有记录；那一次启动器等待先超时就脱离（标准错误留
    诊断），或者先等到工作进程结束就走静默出口，两者都是零输出。"""
    outcome = launch_under_one_ms(box, ccg, "gate_budget_default",
                                  UNIQUE_PATTERN, "default budget")
    if outcome == "detached":
        rows = wait_for_row(box, "gate_budget_default", 1)
        check(len(rows) == 1 and HIT_FRAGMENT in (rows[0]["text"] or ""),
              "default budget: the worker's record is missing the hit: %r"
              % (rows,))
    rc, out, err, _ = pre(box, ccg, "gate_budget_short", UNIQUE_PATTERN,
                          {WAIT: "1", BUDGET: "600"})
    hj.expect_silent(rc, out, err, "short budget")
    check(err == b"" or DETACHED_DIAGNOSTIC in err,
          "short budget: unexpected stderr:\n%s" % hj.clipped(err))
    wait_for_row(box, "gate_budget_short", None)
    check(row_keys(box) == (["gate_budget_default"] if outcome == "detached"
                            else []),
          "short budget: rows left: %r" % row_keys(box))


def case_aging_boundaries(box, ccg, repo):
    """两条老化的边界：票与未认领的记录十分钟、已认领一小时。边界上的
    三行在下一次写票时删掉，边界内五秒的三行留着；读路径不动任何行。"""
    create_lookup_db(box)
    now = hj.now_ms()
    inside = hj.MARGIN_MS
    put_row(box, "age_ticket_edge", now - TICKET_KEEP_MS)
    put_row(box, "age_ticket_in", now - TICKET_KEEP_MS + inside)
    put_row(box, "age_ready_edge", now - TICKET_KEEP_MS, state=1,
            text=READY_TEXT)
    put_row(box, "age_ready_in", now - TICKET_KEEP_MS + inside, state=1,
            text=READY_TEXT)
    put_row(box, "age_claimed_edge", now - hj.HOUR_MS - inside, state=2,
            text=READY_TEXT, claimed_ms=now - hj.HOUR_MS, claimant=CLAIMANT)
    put_row(box, "age_claimed_in", now - hj.HOUR_MS, state=2, text=READY_TEXT,
            claimed_ms=now - hj.HOUR_MS + inside, claimant=CLAIMANT)
    six = ["age_claimed_edge", "age_claimed_in", "age_ready_edge",
           "age_ready_in", "age_ticket_edge", "age_ticket_in"]
    rc, out, err, _ = post(box, ccg, "age_none", extra={POST_WAIT: "100"})
    hj.expect_silent(rc, out, err, "read path before aging")
    check(row_keys(box) == six, "the read path aged rows: %r" % row_keys(box))
    rc, out, err, _ = pre(box, ccg, "age_trigger", UNIQUE_PATTERN,
                          {WAIT: WIDE_WAIT_MS})
    check(rc == 0, "aging trigger: exit code %d, stderr:\n%s"
          % (rc, hj.clipped(err)))
    expect_hit(out, "aging trigger", "PreToolUse")
    check(row_keys(box) == ["age_claimed_in", "age_ready_in",
                            "age_ticket_in"],
          "wrong rows survived aging: %r" % row_keys(box))


def run_hook_scope(box, ccg, *args):
    """在沙盒里的工程目录（第一次调用时新建、还没有设置文件）上跑一条钩
    子作用域命令，返回（退出码、标准错误）。安装与卸载的报告都打在标准错
    误上；装出来的条目以写下的设置文件为准。"""
    proj = os.path.join(box.root, "proj")
    os.makedirs(proj, exist_ok=True)
    r = subprocess.run(
        [ccg, "hook", *args], cwd=proj, capture_output=True,
        env=box.env(), timeout=60)
    return r.returncode, r.stderr


def check_hook_document(label, doc, channel):
    """一份钩子登记文档（插件清单或安装结果）与规格表的期望逐项相同：
    事件集合、每个事件恰好一条、匹配器、超时、文案；命令按渠道核对（插
    件渠道写 `ccg hook <动作>`，安装结果写蹦床脚本路径）。"""
    hooks = doc.get("hooks") if isinstance(doc, dict) else None
    check(isinstance(hooks, dict), "%s: no hooks object" % label)
    check(sorted(hooks) == sorted(EXPECTED_ENTRIES),
          "%s: events are %r, expected %r"
          % (label, sorted(hooks), sorted(EXPECTED_ENTRIES)))
    for event, (script, matcher, timeout, status) in EXPECTED_ENTRIES.items():
        entries = hooks[event]
        check(len(entries) == 1,
              "%s: %s has %d entries" % (label, event, len(entries)))
        entry = entries[0]
        if matcher is None:
            check("matcher" not in entry,
                  "%s: %s carries a matcher %r" % (label, event, entry))
        else:
            check(entry.get("matcher") == matcher,
                  "%s: %s matcher is %r, expected %r"
                  % (label, event, entry.get("matcher"), matcher))
        commands = entry.get("hooks")
        check(isinstance(commands, list) and len(commands) == 1,
              "%s: %s does not carry exactly one hook: %r"
              % (label, event, entry))
        hook = commands[0]
        check(hook.get("type") == "command" and hook.get("timeout") == timeout
              and hook.get("statusMessage") == status,
              "%s: %s hook fields differ: %r" % (label, event, hook))
        command = hook.get("command", "")
        if channel == "plugin":
            wanted = "ccg hook " + script[len("ccg-"):]
            check(command == wanted,
                  "%s: %s command is %r, expected %r"
                  % (label, event, command, wanted))
        else:
            check(script + ".cmd" in command or script + ".sh" in command,
                  "%s: %s command %r does not name the %s trampoline"
                  % (label, event, command, script))


def case_manifest_vs_install(box, ccg, repo):
    """插件清单与安装结果对照：两者的事件集合、匹配器、超时、文案逐项相
    同；安装器在一个干净的工程目录上装出五条自有条目（以写下的设置文件
    为准），卸载删五条。"""
    with open(os.path.join(repo, MANIFEST_REL), encoding="utf-8") as handle:
        manifest = json.load(handle)
    check_hook_document("plugin manifest", manifest, "plugin")
    rc, err = run_hook_scope(box, ccg, "install", "--project")
    check(rc == 0, "install: exit code %d, stderr:\n%s" % (rc, hj.clipped(err)))
    check(b"installed into" in err,
          "install: the install report is missing from stderr:\n%s"
          % hj.clipped(err))
    settings = os.path.join(box.root, "proj", ".claude", "settings.json")
    with open(settings, encoding="utf-8") as handle:
        installed = json.load(handle)
    check_hook_document("installed settings", installed, "trampoline")
    rc, err = run_hook_scope(box, ccg, "uninstall", "--project", "--force")
    check(rc == 0 and b"removed 5 hook commands" in err,
          "uninstall: expected five removed commands, got rc %d and stderr:\n%s"
          % (rc, hj.clipped(err)))


# ---------------------------------------------------------------- 入口

CASES = (
    ("detach_deliver_consume", "脱离、补送、用掉", case_detach_deliver_consume),
    ("failure_event", "工具失败事件上的补送", case_failure_event),
    ("on_time_claim", "按时结束：启动器自己认领注入", case_on_time_claim),
    ("switch_off", "关闭开关回原地查询", case_switch_off),
    ("no_tool_use_id", "没有工具调用编号回原地查询", case_no_tool_use_id),
    ("worker_cannot_start", "工作进程没起来回原地查询",
     case_worker_cannot_start),
    ("crash_discards_ticket", "工作进程崩溃：启动器删票",
     case_crash_discards_ticket),
    ("late_record_bytes", "晚到的记录与原地查询逐字节相同",
     case_late_record_bytes),
    ("dead_worker_ticket", "票里是已退出的进程号：立刻放弃",
     case_dead_worker_ticket),
    ("ticket_without_pid", "票里没有进程号：限量轮询到上限",
     case_ticket_without_pid),
    ("post_wait_one_ms", "等待上限一毫秒：立刻丢弃", case_post_wait_one_ms),
    ("claim_exactly_once", "两个搜索后钩子同时起，信封合计恰好一个",
     case_claim_exactly_once),
    ("busy_journal", "钩子库被占：回原地查询", case_busy_journal),
    ("newer_schema", "结构版本号比自己大：不动文件", case_newer_schema),
    ("corrupt_file", "文件损坏：两边都不动文件", case_corrupt_file),
    ("worker_budget", "工作进程的预算确实交下去了", case_worker_budget),
    ("aging_boundaries", "两条老化的边界", case_aging_boundaries),
    ("manifest_vs_install", "插件清单与安装结果对照",
     case_manifest_vs_install),
)


def main(argv):
    """闸门入口：all 跑全部用例；case 只跑点名的。用例运行器与收尾借用公
    共件的。"""
    if len(argv) < 5:
        print(__doc__.strip())
        return 2
    cmd, ccg, repo, work = argv[1], argv[2], argv[3], argv[4]
    names, usage_error = hj.select_cases(
        "hook_lookup.py", CASES, cmd, argv[5:])
    if usage_error:
        print(usage_error)
        return 2
    failures = 0
    try:
        results = hj.run_cases(
            CASES, LookupSandbox, ccg, repo, work, names, extra_args=(repo,))
        failures = sum(1 for _, passed in results if not passed)
        print("hook-lookup: %d case(s), %d failure(s)"
              % (len(results), failures))
    finally:
        # 等沙盒里脱离出去的工作进程结束再删；有失败时留着现场供查看。
        hj.finish_work(work, failures)
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
