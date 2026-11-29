#!/usr/bin/env python3
"""钩子库闸门的用例与总入口：十七个要手工往钩子库里写行的端到端场景。

钩子摘要的积压记录住在钩子库里（主库旁边那个可以随时丢弃的
ccg-hook.db）。断言存储状态一律看 `ccg hook status --json` 的 digest 节点
计数，必须手工往库里写行的用例才用 Python 自带的 sqlite3 模块造行。不往
生产路径里加测试专用的入口：造现场只靠被测的可执行文件、负载、既有的
测试注入（让进程中止、持有主库的活租约与写锁）和本脚本自己起的子进程。

公共件（沙盒、造行、断言、进程、负载）与金标重放在同目录的
hook_journal.py；这里只有用例本身、用例清单与入口。脚本开在隔离模式下，
模块搜索路径里没有脚本目录，所以先显式把自己的目录插进去再借公共件。

用法（由登记它的 cmake 闸门脚本调起，或手工运行）：
  python -I hook_journal_cases.py <子命令> <ccg.exe> <仓库根> <工作目录> [...]

子命令：
  all                先跑金标重放（同 hook_journal.py 的 golden 子命令），
                     再跑下面全部用例；每个用例自己的沙盒
  case <用例名>...   只跑点名的用例（名字见 CASES）
  child-hold <钩子库> <就绪标记>
                     内部用：在钩子库上开一个写事务、灌到日志文件落了页
                     之后写就绪标记并停住，由父进程杀掉，留下"提交进行到
                     一半被杀"的现场

用例（每个用例先在沙盒里现场索引夹具；索引失败是闸门失败，不是跳过）：
  concurrent          八个用户输入入口同时起、十个文件待汇报，信封合计一
                      个，后两组留到下一轮
  concurrent_reads    三个读文件载体同时起、十二个文件待汇报，信封合计一
                      个，后四组留到下一轮
  hotjournal          提交进行到一半被杀之后，状态命令照常读出、静默出
                      口照常投递
  status_no_db        钩子库不存在时状态命令的摘要节点照旧
  crash_after_claim   认领之后、发出之前进程中止，不重复注入
  aging               老化：待处理二十四小时、已认领一小时、投递二十四
                      小时，边界两侧各一条
  delivery_count      搜索前钩子的投递计数
  legacy_dir          见到旧版积压目录就整个删掉、一个文件都不读
  corrupt_rebuild     库损坏：读路径静默且文件不动，写路径删掉重建
  no_create_on_silent 钩子库不存在时跑静默出口不得建出库文件
  yield_claimant      一分钟内有活着的认领者就让路，认领者已死就照常处理
  newer_schema        结构版本号比自己大：读写两条路径都不动文件
  distinct_files      两个未入库的不同文件各自保留结论
  pretooluse_piggyback 搜索前钩子静默出口的捎带投递
  zero_version        结构版本号为零却有表：写路径重建
  busy_writer         别的进程占着钩子库的写锁超过忙等待：本轮静默
  late_flagged_row    入口之后写入的带标记的行留到下一轮

退出码：0 全部通过；1 有失败（工作目录留着供查看）；2 用法或环境错误。
"""
import json
import os
import shutil
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hook_journal import (  # noqa: E402（隔离模式下要先补模块搜索路径）
    BUSY_TIMEOUT_MS, CRASH_AFTER_CLAIM_ENV, DAY_MS, HOUR_MS, JOURNAL_MAGIC,
    MARGIN_MS, Sandbox, bash_payload, check, child_hold, claimant_token,
    clipped, context_of, create_hook_db, dead_pid, envelopes, expect_counts,
    expect_silent, fast_path_edit, feed, file_hash, finish_work, ghost,
    glob_payload, grep_payload, insert_delivery, insert_entry, kill_quietly,
    now_ms, one_envelope, open_hook_db, payload_bytes, put_ghost,
    read_payload, read_rows, run_cases, run_golden, select_cases,
    session_payload, spawn_detached, start_lock_holder, stop_holder,
    ups_payload, wait_for_file, wait_for_queue, wait_sandbox_quiet)

# ---------------------------------------------------------------- 用例

def race_hooks(box, ccg, action, payload, count):
    """count 个同一种钩子同时起，返回每份输出里的信封文本拼成的清单（退
    出码都必须是 0）。钩子读空标准输入是它的第一步：先让所有进程都走到
    那一步堵着，再一口气关掉它们的标准输入，入口就几乎同时开跑。"""
    procs = [box.start_hook(ccg, action) for _ in range(count)]
    time.sleep(0.3)
    for proc in procs:
        feed(proc, payload_bytes(payload))
    texts = []
    for index, proc in enumerate(procs):
        out, err = proc.communicate(timeout=90)
        check(proc.returncode == 0, "process %d exited %d, stderr:\n%s"
              % (index, proc.returncode, clipped(err)))
        for envelope in envelopes(out):
            texts.append(context_of(envelope))
    return texts


def one_race_envelope(box, ccg, action, payload, count, stem, groups):
    """一场并发冲刷的公共部分：钩子库里先写 groups 个待汇报的文件（每个
    一组，按次序落行），count 个同一种钩子同时起；断言信封合计恰好一
    个，信封里是最早的八组加"等 N 项"，其余各组原样待处理（待处理计数
    等于剩下的组数、已认领 0）。返回（信封文本, 剩下的文件名清单）。"""
    create_hook_db(box.hook_db())
    con = open_hook_db(box.hook_db())
    try:
        stamp = now_ms()
        for group in range(groups):
            norm, display = ghost(box, "%s%d" % (stem, group))
            insert_entry(con, norm, display, stamp)
    finally:
        con.close()
    texts = race_hooks(box, ccg, action, payload, count)
    check(len(texts) == 1,
          "expected exactly one envelope across the %d outputs, saw %d; "
          "envelopes:\n%s"
          % (count, len(texts), "\n---\n".join(texts)))
    text = texts[0]
    for group in range(8):
        check("%s%d.cpp" % (stem, group) in text,
              "%s%d.cpp missing from the one envelope:\n%s"
              % (stem, group, text))
    check("8 个文件" in text, "the envelope must report 8 files:\n%s" % text)
    check("等 %d 项" % (groups - 8) in text,
          "the envelope must report %d omitted groups:\n%s"
          % (groups - 8, text))
    expect_counts(box, ccg, "after the race", pending=groups - 8, claimed=0,
                  need_drain=0)
    rows = read_rows(box.hook_db(), "SELECT norm FROM digest_entry "
                      "ORDER BY id")
    names = [os.path.basename(row["norm"].replace("\\", "/")) for row in rows]
    left = ["%s%d.cpp" % (stem, group) for group in range(8, groups)]
    check(names == left, "rows left after the race: %r, expected %r"
          % (names, left))
    for name in left:
        check(name not in text, "%s was consumed early:\n%s" % (name, text))
    return text, left


def case_concurrent(box, ccg):
    """八个用户输入入口同时起，十个文件待汇报：一次至多认领八组，第一个
    认领者拿走最早的八组；其余七个进程要么在认领事务里看到别人的新认领
    而让路，要么看到认领者还活着而让路。八份输出里信封合计恰好一个，最
    早八组之后的两组留到下一轮；再跑一次入口把它们报完。"""
    _, left = one_race_envelope(box, ccg, "userpromptsubmit", ups_payload(),
                                8, "race_g", 10)
    rc, out, err, _ = box.run_hook(ccg, "userpromptsubmit", ups_payload())
    check(rc == 0, "next round: exit code %d" % rc)
    text = one_envelope(out, "next round", "UserPromptSubmit")
    check("2 个文件" in text and all(name in text for name in left),
          "the next round must report the two groups left over:\n%s" % text)
    expect_counts(box, ccg, "after the next round", pending=0, claimed=0,
                  need_drain=0)


def case_concurrent_reads(box, ccg):
    """三个读文件载体同时起（搜索前钩子的机会式冲刷），十二个文件待汇
    报：第一个认领者拿走最早的八组，另外两个进程让路。三份输出里信封合
    计恰好一个，后四组留到下一轮；投递计数 1。"""
    one_race_envelope(box, ccg, "pretooluse",
                      read_payload(os.path.join(box.src, "circle.cpp")),
                      3, "race_r", 12)
    expect_counts(box, ccg, "after the race", flushes=1)


def case_hotjournal(box, ccg):
    """提交进行到一半被杀：日志文件头有效、留在库旁边。之后状态命令照
    常读出（读写连接自动回放，被杀事务改过的行回到原样）、静默出口照常
    投递、日志文件消失。"""
    db = box.hook_db()
    create_hook_db(db)
    con = open_hook_db(db)
    try:
        stamp = now_ms()
        for stem in ("hot_a", "hot_b"):
            norm, display = ghost(box, stem)
            insert_entry(con, norm, display, stamp)
    finally:
        con.close()
    journal = db + "-journal"
    ready = os.path.join(box.root, "hold.ready")
    child = spawn_detached(
        [sys.executable, "-I", "-B", "-X", "utf8", os.path.abspath(__file__),
         "child-hold", db, ready], box.root, box.env())
    try:
        check(wait_for_file(ready), "the holding child never became ready")
        with open(ready, encoding="utf-8") as handle:
            marker = handle.read()
        check(marker.startswith("spilled"),
              "the holding child spilled no pages to the journal: %r"
              % (marker,))
    finally:
        # 现场就是要它死在事务里：就绪与否都杀掉。
        kill_quietly(child)
    check(os.path.isfile(journal), "no journal file left by the killed child")
    with open(journal, "rb") as handle:
        head = handle.read(8)
    check(head == JOURNAL_MAGIC, "journal header is not valid: %s" % head.hex())
    check(os.path.getsize(journal) > 512,
          "journal holds no page records (%d bytes)" % os.path.getsize(journal))
    expect_counts(box, ccg, "after the kill", pending=2, claimed=0)
    check(not os.path.exists(journal),
          "the status command must roll the hot journal back and remove it")
    rc, out, err, _ = box.run_hook(
        ccg, "pretooluse", read_payload(os.path.join(box.src, "circle.cpp")))
    check(rc == 0, "pretooluse after the kill: exit code %d, stderr:\n%s"
          % (rc, clipped(err)))
    text = one_envelope(out, "pretooluse after the kill", "PreToolUse")
    for stem in ("hot_a.cpp", "hot_b.cpp"):
        check(stem in text, "%s missing from the envelope:\n%s" % (stem, text))
    expect_counts(box, ccg, "after the delivery", pending=0, claimed=0,
                  flushes=1)


def case_status_no_db(box, ccg):
    """钩子库不存在：状态命令的摘要节点照旧——库文件路径照报、四个计数
    为 0，协调事件与最近一次运行不受影响。"""
    digest = expect_counts(box, ccg, "no hook database", pending=0, claimed=0,
                           need_drain=0, flushes=0)
    check(not os.path.exists(box.hook_db()),
          "the status command must not create the hook database")
    events = digest.get("coordEvents")
    check(isinstance(events, dict) and events.get("run-finish") == 1,
          "coordEvents must still report the index run, saw %r" % (events,))
    check(isinstance(digest.get("lastRun"), dict),
          "lastRun must still be reported, saw %r" % (digest,))


def case_crash_after_claim(box, ccg):
    """认领事务提交之后、发出之前进程中止：行留作已认领，标准输出为空；
    再跑一次保持静默（已认领的行绝不重放），文件里只有那一行。"""
    create_hook_db(box.hook_db())
    put_ghost(box, "crash_a")
    rc, out, err, _ = box.run_hook(ccg, "userpromptsubmit", ups_payload(),
                                   {CRASH_AFTER_CLAIM_ENV: "1"})
    check(rc != 0, "the injection did not abort the hook (exit code %d)" % rc)
    check(out.strip() == b"", "the aborted hook must not emit, saw:\n%r"
          % (out[:600],))
    expect_counts(box, ccg, "after the crash", pending=0, claimed=1)
    rc, out, err, _ = box.run_hook(ccg, "userpromptsubmit", ups_payload())
    expect_silent(rc, out, err, "prompt after the crash")
    rows = read_rows(box.hook_db(), "SELECT state, claimant FROM digest_entry")
    check(len(rows) == 1 and rows[0]["state"] == 1,
          "exactly one claimed row must remain, saw %r" % (rows,))
    check(str(rows[0]["claimant"]).startswith("pid:"),
          "the claimed row must carry the dead claimant's token: %r" % (rows,))


def case_aging(box, ccg):
    """老化：待处理二十四小时、已认领一小时、投递二十四小时；边界两侧
    各一条。窗口外的那条正好落在边界上（到了时限就删），窗口内的那条离
    边界五秒（留出两个进程之间的时钟余量）。认领者写成一个不存在的进
    程号，免得让路判定插手。"""
    db = box.hook_db()
    create_hook_db(db)
    now = now_ms()
    keep_norm, keep_display = ghost(box, "age_keep")
    drop_norm, drop_display = ghost(box, "age_drop")
    con = open_hook_db(db)
    try:
        insert_entry(con, keep_norm, keep_display, now - DAY_MS + MARGIN_MS)
        insert_entry(con, drop_norm, drop_display, now - DAY_MS)
        kept = insert_entry(con, keep_norm, keep_display, now, state=1,
                            claimed_ms=now - HOUR_MS + MARGIN_MS,
                            claimant=claimant_token(999_999), line=2)
        insert_entry(con, drop_norm, drop_display, now, state=1,
                     claimed_ms=now - HOUR_MS,
                     claimant=claimant_token(999_999), line=2)
        insert_delivery(con, now - DAY_MS + MARGIN_MS)
        insert_delivery(con, now - DAY_MS)
    finally:
        con.close()
    rc, out, err, _ = box.run_hook(ccg, "userpromptsubmit", ups_payload())
    check(rc == 0, "aging prompt: exit code %d, stderr:\n%s"
          % (rc, clipped(err)))
    text = one_envelope(out, "aging prompt", "UserPromptSubmit")
    check("age_keep.cpp" in text, "the entry inside the window must be "
          "reported:\n%s" % text)
    check("age_drop.cpp" not in text,
          "the entry at the 24-hour boundary must be aged out before the "
          "claim:\n%s" % text)
    expect_counts(box, ccg, "after the prompt", pending=0, claimed=1,
                  need_drain=0, flushes=1)
    rows = read_rows(db, "SELECT id FROM digest_entry")
    check([r["id"] for r in rows] == [kept],
          "only the claimed row inside the window may remain, saw %r"
          % (rows,))
    deliveries = read_rows(db, "SELECT source, ts_ms FROM digest_delivery")
    check(len(deliveries) == 1,
          "only the delivery inside the window may remain, saw %r"
          % (deliveries,))
    # 只剩一条已认领的旧记录、没有待处理：下一次入口顺手老化把它删掉。
    con = open_hook_db(db)
    try:
        con.execute("UPDATE digest_entry SET claimed_ms = ? WHERE id = ?",
                    (now - HOUR_MS - 1000, kept))
    finally:
        con.close()
    rc, out, err, _ = box.run_hook(ccg, "userpromptsubmit", ups_payload())
    expect_silent(rc, out, err, "prompt with only a stale claim")
    expect_counts(box, ccg, "after the stale claim aged", pending=0, claimed=0)
    rows = read_rows(db, "SELECT id FROM digest_entry")
    check(rows == [], "the stale claim must be aged out, saw %r" % (rows,))


def case_delivery_count(box, ccg):
    """投递计数只数真的投递了的搜索前钩子：读文件载体投递两次计 2；没
    有积压时的同一条事件不投递、不计数。"""
    create_hook_db(box.hook_db())
    read = read_payload(os.path.join(box.src, "circle.cpp"))
    put_ghost(box, "cnt_a")
    put_ghost(box, "cnt_b")
    rc, out, err, _ = box.run_hook(ccg, "pretooluse", read)
    check(rc == 0, "first read: exit code %d" % rc)
    one_envelope(out, "first read", "PreToolUse")
    expect_counts(box, ccg, "after the first delivery", pending=0, claimed=0,
                  flushes=1)
    put_ghost(box, "cnt_c")
    rc, out, err, _ = box.run_hook(ccg, "pretooluse", read)
    check(rc == 0, "second read: exit code %d" % rc)
    one_envelope(out, "second read", "PreToolUse")
    rc, out, err, _ = box.run_hook(ccg, "pretooluse", read)
    expect_silent(rc, out, err, "read without a backlog")
    expect_counts(box, ccg, "after the third read", pending=0, claimed=0,
                  flushes=2)


def write_legacy_dir(box):
    """照旧版的文件目录手搭一个积压目录：一条待处理的记录文件、一个认
    领时改名的文件、一把空的消费者锁文件、一个投递标记。记录文件的内容照
    旧版的形状写（规范化路径是绝对路径），但从不被读——见到旧目录就整个
    删掉。"""
    legacy = box.legacy_dir()
    shutil.rmtree(legacy, ignore_errors=True)
    os.makedirs(legacy)
    records = (("pending-1700000000000.json", "legacy_old", 1),
               ("claimed-1700000000001.json", "legacy_gone", 2))
    for name, stem, stamp in records:
        norm, display = ghost(box, stem)
        record = {"v": 1, "path": display, "norm": norm, "have_line": True,
                  "line": 1, "lines": 1, "comment_only": False,
                  "need_drain": False, "ts": stamp}
        with open(os.path.join(legacy, name), "w", encoding="utf-8") as handle:
            handle.write(json.dumps(record))
    for name in ("flush.lock", "flushed-pretooluse-1700000000002"):
        with open(os.path.join(legacy, name), "w", encoding="utf-8") as handle:
            handle.write("")


def case_legacy_dir(box, ccg):
    """见到旧版积压目录就整个删掉、一个文件都不读：升级那一刻还没汇报
    的旧积压就此丢弃，钩子库不存在时冲刷入口也不建库。钩子库里有积压
    时旧目录照样被删，投递的是库里的那几条、不是旧目录里的记录。"""
    write_legacy_dir(box)
    rc, out, err, _ = box.run_hook(ccg, "userpromptsubmit", ups_payload())
    expect_silent(rc, out, err, "prompt with only the legacy directory")
    check(not os.path.exists(box.legacy_dir()),
          "the legacy directory must be removed")
    check(not os.path.exists(box.hook_db()),
          "the legacy directory alone must not bring the hook database into "
          "being")
    create_hook_db(box.hook_db())
    put_ghost(box, "fresh_a")
    put_ghost(box, "fresh_b")
    write_legacy_dir(box)
    rc, out, err, _ = box.run_hook(ccg, "userpromptsubmit", ups_payload())
    check(rc == 0, "prompt with the legacy directory: exit code %d" % rc)
    text = one_envelope(out, "prompt with the legacy directory",
                        "UserPromptSubmit")
    for stem in ("fresh_a.cpp", "fresh_b.cpp"):
        check(stem in text, "%s missing from the envelope:\n%s" % (stem, text))
    check("legacy_old.cpp" not in text,
          "a legacy record must never be reported:\n%s" % text)
    check(not os.path.exists(box.legacy_dir()),
          "the legacy directory must be removed even with a backlog")
    expect_counts(box, ccg, "after the legacy prompt", pending=0, claimed=0)


def case_corrupt_rebuild(box, ccg):
    """库文件是随机字节。读路径（用户输入钩子、状态命令）静默、文件一个
    字节不动、不向标准错误打印；写路径（活租约下的编辑后钩子走快速路径
    写一条记录）把文件删掉重建，记录写进新库。"""
    db = box.hook_db()
    with open(db, "wb") as handle:
        handle.write(os.urandom(64 * 1024))
    before = file_hash(db)
    rc, out, err, _ = box.run_hook(ccg, "userpromptsubmit", ups_payload())
    expect_silent(rc, out, err, "prompt on a corrupt database",
                  stderr_empty=True)
    expect_counts(box, ccg, "status on a corrupt database", pending=0,
                  claimed=0, need_drain=0, flushes=0)
    check(file_hash(db) == before, "the read path must not touch the file")
    holder = start_lock_holder(box, ccg)
    try:
        rc, out, err, _ = fast_path_edit(box, ccg)
    finally:
        stop_holder(holder)
    expect_silent(rc, out, err, "fast path on a corrupt database")
    expect_counts(box, ccg, "after the rebuild", pending=1, claimed=0,
                  need_drain=1)
    con = open_hook_db(db)
    try:
        version = con.execute("PRAGMA user_version").fetchone()[0]
        epoch = con.execute(
            "SELECT value FROM hook_meta WHERE key = 'epoch'").fetchone()
    finally:
        con.close()
    check(version == 1, "rebuilt database must be at version 1, saw %r"
          % (version,))
    check(epoch is not None, "rebuilt database must carry an epoch row")
    rows = read_rows(db, "SELECT path FROM digest_entry")
    check(len(rows) == 1, "exactly the new record must be in the rebuilt "
          "database, saw %r" % (rows,))


def case_no_create_on_silent(box, ccg):
    """钩子库不存在：用户输入、会话开始、读文件载体各跑一次静默出口，
    库文件仍不存在（读路径绝不建库）。"""
    rc, out, err, _ = box.run_hook(ccg, "userpromptsubmit", ups_payload())
    expect_silent(rc, out, err, "prompt without a hook database")
    rc, out, err, _ = box.run_hook(ccg, "sessionstart", session_payload())
    check(rc == 0, "sessionstart without a hook database: exit code %d" % rc)
    rc, out, err, _ = box.run_hook(
        ccg, "pretooluse", read_payload(os.path.join(box.src, "circle.cpp")))
    expect_silent(rc, out, err, "read carrier without a hook database")
    check(not os.path.exists(box.hook_db()),
          "a silent exit must not create the hook database")


def case_yield_claimant(box, ccg):
    """一分钟内有别人的认领：认领者进程还活着就让路（静默、行原样留
    着）；认领者已经死了就照常处理剩下的积压。别人的认领行不是自己的，
    发出之后不会被删，留到一小时后老化。"""
    db = box.hook_db()
    create_hook_db(db)
    norm, display = ghost(box, "yield_a")
    con = open_hook_db(db)
    try:
        stamp = now_ms()
        insert_entry(con, norm, display, stamp)
        other = insert_entry(con, norm, display, stamp, state=1,
                             claimed_ms=stamp,
                             claimant=claimant_token(os.getpid()), line=2)
    finally:
        con.close()
    rc, out, err, _ = box.run_hook(ccg, "userpromptsubmit", ups_payload())
    expect_silent(rc, out, err, "prompt with a live claimant")
    expect_counts(box, ccg, "the live claimant was yielded to", pending=1,
                  claimed=1)
    con = open_hook_db(db)
    try:
        con.execute("UPDATE digest_entry SET claimant = ?, claimed_ms = ? "
                    "WHERE id = ?",
                    (claimant_token(dead_pid()), now_ms(), other))
    finally:
        con.close()
    rc, out, err, _ = box.run_hook(ccg, "userpromptsubmit", ups_payload())
    check(rc == 0, "prompt with a dead claimant: exit code %d" % rc)
    text = one_envelope(out, "prompt with a dead claimant", "UserPromptSubmit")
    check("yield_a.cpp" in text, "the backlog must be reported:\n%s" % text)
    expect_counts(box, ccg, "after the dead claimant", pending=0, claimed=1)


def case_newer_schema(box, ccg):
    """结构版本号比自己大：读写两条路径都不动文件。用户输入钩子静默、
    状态命令四个计数为 0；活租约下的编辑后钩子把那条记录静默放弃。"""
    db = box.hook_db()
    create_hook_db(db)
    put_ghost(box, "newer_a")
    con = open_hook_db(db)
    try:
        con.execute("PRAGMA user_version = 99")
    finally:
        con.close()
    before = file_hash(db)
    rc, out, err, _ = box.run_hook(ccg, "userpromptsubmit", ups_payload())
    expect_silent(rc, out, err, "prompt on a newer database",
                  stderr_empty=True)
    expect_counts(box, ccg, "status on a newer database", pending=0,
                  claimed=0, need_drain=0, flushes=0)
    check(file_hash(db) == before, "the read path must not touch the file")
    holder = start_lock_holder(box, ccg)
    try:
        rc, out, err, _ = fast_path_edit(box, ccg)
    finally:
        stop_holder(holder)
    expect_silent(rc, out, err, "fast path on a newer database",
                  stderr_empty=True)
    check(file_hash(db) == before, "the write path must not touch the file")
    expect_counts(box, ccg, "after the dropped record", pending=0, claimed=0)


def case_distinct_files(box, ccg):
    """两个库里都没有的不同文件必须各自保留自己的结论：一个信封里两个
    文件名都在。"""
    create_hook_db(box.hook_db())
    put_ghost(box, "ghost_one")
    put_ghost(box, "ghost_two")
    rc, out, err, _ = box.run_hook(ccg, "userpromptsubmit", ups_payload())
    check(rc == 0, "prompt: exit code %d" % rc)
    text = one_envelope(out, "distinct files", "UserPromptSubmit")
    for stem in ("ghost_one.cpp", "ghost_two.cpp"):
        check(stem in text,
              "%s missing (a file conclusion was folded away):\n%s"
              % (stem, text))


def case_pretooluse_piggyback(box, ccg):
    """搜索前钩子静默出口的捎带投递。读文件载体只投递不查图（一个信
    封、两条积压在场、符号注入不得出现）；无积压时同一条事件零输出；零
    命中的搜索、非查找的命令、通配载体各投递一条；命中注入的出口不捎带
    （五行在场、文件结论不在场、那条记录原样待处理）；投递计数为 4。"""
    create_hook_db(box.hook_db())
    read = read_payload(os.path.join(box.src, "circle.cpp"))
    put_ghost(box, "ghost_flush_a")
    put_ghost(box, "ghost_flush_b")
    rc, out, err, _ = box.run_hook(ccg, "pretooluse", read)
    check(rc == 0, "read carrier: exit code %d" % rc)
    text = one_envelope(out, "read carrier", "PreToolUse")
    for stem in ("ghost_flush_a.cpp", "ghost_flush_b.cpp"):
        check(stem in text, "%s missing from the envelope:\n%s" % (stem, text))
    check("shape::pi(" not in text,
          "Read must not run the symbol query, saw injection:\n%s" % text)
    expect_counts(box, ccg, "after the read carrier", pending=0, claimed=0,
                  flushes=1)
    rc, out, err, _ = box.run_hook(ccg, "pretooluse", read)
    expect_silent(rc, out, err, "read carrier without a backlog")
    put_ghost(box, "ghost_flush_c")
    rc, out, err, _ = box.run_hook(ccg, "pretooluse",
                                   grep_payload("no_such_symbol_zz9"))
    check(rc == 0, "grep miss: exit code %d" % rc)
    text = one_envelope(out, "grep miss carrier", "PreToolUse")
    check("ghost_flush_c.cpp" in text, "the grep miss carrier must deliver:\n%s"
          % text)
    put_ghost(box, "ghost_flush_e")
    rc, out, err, _ = box.run_hook(ccg, "pretooluse", bash_payload("ls"))
    check(rc == 0, "bash non-search: exit code %d" % rc)
    text = one_envelope(out, "bash non-search carrier", "PreToolUse")
    check("ghost_flush_e.cpp" in text, "the bash carrier must deliver:\n%s"
          % text)
    put_ghost(box, "ghost_flush_f")
    rc, out, err, _ = box.run_hook(ccg, "pretooluse",
                                   glob_payload("src/**/*.cpp"))
    check(rc == 0, "glob carrier: exit code %d" % rc)
    text = one_envelope(out, "glob carrier", "PreToolUse")
    check("ghost_flush_f.cpp" in text, "the glob carrier must deliver:\n%s"
          % text)
    put_ghost(box, "ghost_flush_d")
    rc, out, err, _ = box.run_hook(ccg, "pretooluse", grep_payload("pi"))
    check(rc == 0, "grep hit: exit code %d" % rc)
    text = one_envelope(out, "grep hit", "PreToolUse")
    check("[ccg] shape::pi(" in text,
          "the grep hit must inject the symbol block, saw:\n%s" % text)
    check("ghost_flush_d.cpp" not in text,
          "a symbol-injection hit must not carry the digest, saw:\n%s" % text)
    expect_counts(box, ccg, "after the piggyback round", pending=1, claimed=0,
                  flushes=4)


def case_zero_version(box, ccg):
    """结构版本号为零却有表（带建打开成功却一句建表语句都没跑的半截
    库）：写路径把它删掉重建——旧行没了、库代号换新、结构版本号 1，只
    留下新写的那条记录。"""
    db = box.hook_db()
    create_hook_db(db)
    put_ghost(box, "half_old")
    con = open_hook_db(db)
    try:
        con.execute("PRAGMA user_version = 0")
        old_epoch = con.execute(
            "SELECT value FROM hook_meta WHERE key = 'epoch'").fetchone()[0]
    finally:
        con.close()
    holder = start_lock_holder(box, ccg)
    try:
        rc, out, err, _ = fast_path_edit(box, ccg)
    finally:
        stop_holder(holder)
    expect_silent(rc, out, err, "fast path on a zero-version database")
    expect_counts(box, ccg, "after the rebuild", pending=1, claimed=0,
                  need_drain=1)
    con = open_hook_db(db)
    try:
        version = con.execute("PRAGMA user_version").fetchone()[0]
        epoch = con.execute(
            "SELECT value FROM hook_meta WHERE key = 'epoch'").fetchone()[0]
    finally:
        con.close()
    check(version == 1, "rebuilt database must be at version 1, saw %r"
          % (version,))
    check(epoch != old_epoch, "the rebuild must write a fresh epoch")
    rows = read_rows(db, "SELECT need_queue FROM digest_entry")
    check(len(rows) == 1 and rows[0]["need_queue"] == 1,
          "only the new flagged record may remain, saw %r" % (rows,))


def case_busy_writer(box, ccg):
    """别的进程占着钩子库的写锁超过忙等待：本轮静默、退出码 0。读路径
    （认领事务开不出来）什么都不改，锁放开之后照常投递；写路径（写记录
    的事务开不出来）把那条记录静默放弃。"""
    db = box.hook_db()
    create_hook_db(db)
    put_ghost(box, "busy_a")
    put_ghost(box, "busy_b")
    lock = open_hook_db(db)
    try:
        lock.execute("BEGIN IMMEDIATE")
        rc, out, err, ms = box.run_hook(ccg, "userpromptsubmit", ups_payload())
        lock.execute("ROLLBACK")
        expect_silent(rc, out, err, "prompt while the hook database is locked",
                      stderr_empty=True)
        check(ms >= BUSY_TIMEOUT_MS,
              "the prompt must wait out the busy timeout before giving up, "
              "it returned after %.0f ms" % ms)
        expect_counts(box, ccg, "after the locked prompt", pending=2,
                      claimed=0)
        rc, out, err, _ = box.run_hook(ccg, "userpromptsubmit", ups_payload())
        check(rc == 0, "prompt after the lock was released: exit code %d" % rc)
        one_envelope(out, "prompt after the lock was released",
                     "UserPromptSubmit")
        expect_counts(box, ccg, "after the delivery", pending=0, claimed=0)
        holder = start_lock_holder(box, ccg)
        try:
            lock.execute("BEGIN IMMEDIATE")
            try:
                rc, out, err, ms = fast_path_edit(box, ccg)
            finally:
                lock.execute("ROLLBACK")
        finally:
            stop_holder(holder)
        expect_silent(rc, out, err,
                      "fast path while the hook database is locked",
                      stderr_empty=True)
        check(ms >= BUSY_TIMEOUT_MS,
              "the fast path must wait out the busy timeout before giving "
              "up, it returned after %.0f ms" % ms)
        expect_counts(box, ccg, "after the dropped record", pending=0,
                      claimed=0)
    finally:
        lock.close()


def case_late_flagged_row(box, ccg):
    """入口之后写入的带标记的行留到下一轮。早先的两条先提交（入口要看得
    见它们），再由本进程用一个空的写事务占住钩子库的写锁：冲刷入口读过之
    后，把带标记的路径并入主库队列这一步是看得见的（主库的队列表里出现
    那个路径），就在这时往钩子库里再写一条带标记的行、提交放开锁——清标
    记的事务在锁上等（忙等待 150 毫秒），拿到锁后只看入口记下的上限，后
    来那条的标记必须原样留着。第二轮把它并入队列并清标记；第三轮队列已收
    敛，三组一起汇报。"""
    db = box.hook_db()
    p1_norm, p1_display = ghost(box, "late_1")
    p2_norm, p2_display = ghost(box, "late_2")
    p3_norm, p3_display = ghost(box, "late_3")
    create_hook_db(db)
    lock = open_hook_db(db)
    try:
        stamp = now_ms()
        lock.execute("BEGIN IMMEDIATE")
        first = insert_entry(lock, p1_norm, p1_display, stamp,
                             need_queue=True)
        insert_entry(lock, p2_norm, p2_display, stamp)
        lock.execute("COMMIT")
        lock.execute("BEGIN IMMEDIATE")
        proc = box.start_hook(ccg, "userpromptsubmit")
        feed(proc, payload_bytes(ups_payload()))
        queued = wait_for_queue(box, p1_norm, proc)
        check(queued, "the first round never merged the flagged path into "
              "the main database queue")
        late = insert_entry(lock, p3_norm, p3_display, now_ms(),
                            need_queue=True)
        lock.execute("COMMIT")
        out, err = proc.communicate(timeout=90)
        expect_silent(proc.returncode, out, err, "first round")
        wait_sandbox_quiet(box.root)
        expect_counts(box, ccg, "after the first round", pending=3,
                      claimed=0, need_drain=1)
        rows = read_rows(
            db, "SELECT id, need_queue FROM digest_entry ORDER BY id")
        check(rows == [{"id": first, "need_queue": 0},
                       {"id": first + 1, "need_queue": 0},
                       {"id": late, "need_queue": 1}],
              "the row written after the entry must keep its flag: %r"
              % (rows,))
        rc, out, err, _ = box.run_hook(ccg, "userpromptsubmit", ups_payload())
        expect_silent(rc, out, err, "second round")
        wait_sandbox_quiet(box.root)
        expect_counts(box, ccg, "after the second round", pending=3,
                      claimed=0, need_drain=0)
        rc, out, err, _ = box.run_hook(ccg, "userpromptsubmit", ups_payload())
        check(rc == 0, "third round: exit code %d" % rc)
        text = one_envelope(out, "third round", "UserPromptSubmit")
        check("3 个文件" in text, "the third round must report all three "
              "files:\n%s" % text)
        expect_counts(box, ccg, "after the third round", pending=0, claimed=0)
    finally:
        lock.close()


# ---------------------------------------------------------------- 入口

CASES = (
    ("concurrent", "八个用户输入入口同时起、十个文件待汇报", case_concurrent),
    ("concurrent_reads", "三个读文件载体同时起、十二个文件待汇报",
     case_concurrent_reads),
    ("hotjournal", "提交进行到一半被杀", case_hotjournal),
    ("status_no_db", "钩子库不存在时状态命令的摘要节点照旧", case_status_no_db),
    ("crash_after_claim", "认领之后发出之前进程中止", case_crash_after_claim),
    ("aging", "老化", case_aging),
    ("delivery_count", "搜索前钩子的投递计数", case_delivery_count),
    ("legacy_dir", "见到旧版积压目录就删", case_legacy_dir),
    ("corrupt_rebuild", "库损坏后由写路径重建", case_corrupt_rebuild),
    ("no_create_on_silent", "钩子库不存在时静默出口不建库",
     case_no_create_on_silent),
    ("yield_claimant", "让路判定", case_yield_claimant),
    ("newer_schema", "结构版本号比自己大", case_newer_schema),
    ("distinct_files", "不同文件不折叠", case_distinct_files),
    ("pretooluse_piggyback", "搜索前钩子的捎带投递", case_pretooluse_piggyback),
    ("zero_version", "结构版本号为零却有表", case_zero_version),
    ("busy_writer", "写锁被占超过忙等待", case_busy_writer),
    ("late_flagged_row", "入口之后写入的带标记的行留到下一轮",
     case_late_flagged_row),
)


def main(argv):
    """闸门入口：all 先跑金标重放再跑全部用例；case 只跑点名的用例；
    child-hold 是用例自己起的子进程走的内部子命令。"""
    if len(argv) >= 2 and argv[1] == "child-hold":
        if len(argv) < 4:
            print(__doc__.strip())
            return 2
        return child_hold(argv[2], argv[3])
    if len(argv) < 5:
        print(__doc__.strip())
        return 2
    cmd, ccg, repo, work = argv[1], argv[2], argv[3], argv[4]
    names, usage_error = select_cases(
        "hook_journal_cases.py", CASES, cmd, argv[5:])
    if usage_error:
        print(usage_error)
        return 2
    failures = 0
    try:
        if cmd == "all":
            failures += 0 if run_golden(
                ccg, repo, os.path.join(work, "golden")) else 1
        results = run_cases(CASES, Sandbox, ccg, repo, work, names)
        failures += sum(1 for _, passed in results if not passed)
        print("hook-journal: %d case(s), %d failure(s)"
              % (len(results), failures))
    finally:
        finish_work(work, failures)
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
