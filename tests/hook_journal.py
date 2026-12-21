#!/usr/bin/env python3
"""钩子库的脚本闸门的公共件与金标重放：主库旁边那个可以随时丢弃的
ccg-hook.db。

钩子摘要的积压记录住在钩子库里；断言存储状态一律看 `ccg hook status
--json` 的 digest 节点计数，必须手工往库里写行的用例才用 Python 自带的
sqlite3 模块造行（Python 写的库与 ccg 写的是同一个文件格式：表结构、
结构版本号与库代号那一行都按 ccg 的建库文本来）。不往生产路径里加测试
专用的入口：造现场只靠被测的可执行文件、负载、既有的两种测试注入（让
进程中止、持有主库的活租约与写锁）和脚本自己起的子进程。

本文件只装公共件（沙盒、造行、断言、进程、负载、两个闸门共用的用例运行
器与子命令解析）与金标重放，另带金标重放自己的入口。闸门的十六个用例与
总入口在同目录的 hook_journal_cases.py，正则查询的闸门在同目录的
hook_lookup.py；两个脚本都显式把自己的目录插进模块搜索路径后从这里借公
共件（脚本开在隔离模式下，搜索路径里没有脚本目录）。

用法（金标重放；手工运行，或由别的脚本调起）：
  python -I hook_journal.py golden <ccg.exe> <仓库根> <工作目录> [清单]

golden 把金标清单（缺省 tests/fixtures/hook-journal/golden.json）里的十六
项按录制的先后重放一遍：同样的记录按同样的先后写进钩子库、跑同样的负
载，标准输出与期望逐字节比对（会话开始与编辑后两条只比从"[ccg] 批次
完成："起的摘要段），状态输出按字段比对。清单是在钩子摘要还走文件目录
时用真实可执行文件录的，它是"注入文本逐字节不变"的依据。清单里不出现
任何本机路径：沙盒源码目录的绝对路径一律写成占位符 {SRC}，重放时换成
真实的源码目录。

退出码：0 全部相同；1 有差异或重放没跑成（工作目录留着供查看）；2 用法
或环境错误。
"""
import ctypes
import hashlib
import json
import os
import shutil
import sqlite3
import subprocess
import sys
import time
import traceback

MANIFEST_REL = "tests/fixtures/hook-journal/golden.json"
FIXTURE_REL = "tests/fixtures/sample1"
DIGEST_MARK = "[ccg] 批次完成："
HOOK_DB_NAME = "ccg-hook.db"
MAIN_DB_NAME = "ccg.db"
LEGACY_DIR_NAME = "hook-digest"
JOURNAL_MAGIC = bytes.fromhex("d9d505f920a163d7")

# 既有测试注入的环境变量名：持有主库活租约与写锁的更新持有者（写就绪标
# 记）、认领事务提交之后让进程中止。
HOLD_LOCK_ENV = "CCG_TEST_HOLD_WRITE_LOCK_MS"
CLAIM_MARKER_ENV = "CCG_TEST_CLAIM_MARKER"
CRASH_AFTER_CLAIM_ENV = "CCG_TEST_CRASH_AFTER_DIGEST_CLAIM"

# 钩子库的忙等待（毫秒）：写锁被占时 ccg 最多等这么久。
BUSY_TIMEOUT_MS = 150

DAY_MS = 86_400_000
HOUR_MS = 3_600_000
# 时钟余量：老化比较用的是 ccg 进程自己读到的时刻，比这里造行时的时刻
# 晚几十毫秒到几秒。"窗口内"的那一侧至少留出这么宽，才不会被那点晚到
# 删掉；"窗口外"的那一侧就放在边界上，晚到只会让它更该删。
MARGIN_MS = 5_000

# 持有主库写锁的更新持有者睡多久（毫秒）：要够闸门在它睡着时跑完钩子。
HOLD_MS = 4000

# 录制流程里三处不是"清空存放处、写记录、跑钩子"的项，按编号写死在这里：
# 两次状态命令是在记录写入之后、钩子运行之前跑的（它们汇报的正是
# "记录写好了、还没人认领"的样子，所以要先替紧跟其后的钩子项备好记录）；
# "排空之后的提示"沿用上一次留下的那条带标记的记录；"编辑后钩子"跑之前
# 先给 circle.cpp 追加录制时追加的同一行。
STATUS_AFTER_RECORDS = ("04", "11")
KEEP_STORE = "13"
APPEND_BEFORE = {"15": "\nint dg_alpha() { return 1; }\n"}
WAIT_QUIET_AFTER = ("12", "15")

# 与 ccg 建库时跑的整段文本一致：三张表、一个索引、结构版本号 1。
HOOK_DB_DDL = """
CREATE TABLE digest_entry (
    id INTEGER PRIMARY KEY AUTOINCREMENT, norm TEXT NOT NULL,
    path TEXT NOT NULL,
    have_line INTEGER NOT NULL DEFAULT 0, line INTEGER NOT NULL DEFAULT 1,
    nlines INTEGER NOT NULL DEFAULT 1, comment_only INTEGER NOT NULL DEFAULT 0,
    need_queue INTEGER NOT NULL DEFAULT 0, state INTEGER NOT NULL DEFAULT 0,
    written_ms INTEGER NOT NULL, claimed_ms INTEGER, claimant TEXT);
CREATE INDEX digest_entry_state ON digest_entry(state, written_ms);
CREATE TABLE digest_delivery (id INTEGER PRIMARY KEY, source TEXT NOT NULL,
    ts_ms INTEGER NOT NULL);
CREATE TABLE hook_meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);
PRAGMA user_version = 1;
"""


def now_ms():
    return int(time.time() * 1000)


def forward(path):
    return os.path.abspath(path).replace("\\", "/")


def same_path(a, b):
    return os.path.normcase(forward(a)) == os.path.normcase(forward(b))


class GateFailure(Exception):
    """一条断言不成立：用例失败，换下一个用例继续。"""


def check(cond, message):
    if not cond:
        raise GateFailure(message)


# ---------------------------------------------------------------- 沙盒与钩子

class Sandbox:
    """一个测试沙盒：源码目录拷自夹具，产出文件夹是 layout，配置名单独给。
    钩子的工作目录是源码目录（展示路径才相对化）。"""

    def __init__(self, root, fixture, config):
        self.root = os.path.abspath(root)
        self.fixture = fixture
        self.src = os.path.join(self.root, "src")
        self.layout = os.path.join(self.root, "layout")
        self.config = config
        self.config_dir = os.path.join(self.layout, config)

    def fresh(self):
        shutil.rmtree(self.root, ignore_errors=True)
        os.makedirs(self.root)
        shutil.copytree(self.fixture, self.src)

    def env(self, extra=None):
        env = dict(os.environ)
        for key in ("CCG_DB", "CCG_CRASH_DUMP_DIR"):
            env.pop(key, None)
        # 宿主环境里残留的测试注入不得漏进闸门：用例要的注入由自己给。
        for key in [k for k in env if k.startswith("CCG_TEST_")]:
            env.pop(key, None)
        if extra:
            env.update(extra)
        return env

    def hook_db(self):
        return os.path.join(self.config_dir, HOOK_DB_NAME)

    def main_db(self):
        return os.path.join(self.config_dir, MAIN_DB_NAME)

    def legacy_dir(self):
        return os.path.join(self.config_dir, LEGACY_DIR_NAME)

    def hook_args(self, ccg, action):
        return [ccg, "hook", action,
                "-o", self.layout, "--config", self.config]

    def index(self, ccg):
        args = [ccg, "index", self.src,
                "-o", self.layout, "--config", self.config]
        r = subprocess.run(
            args, capture_output=True, text=True, errors="replace",
            env=self.env(), cwd=self.root, timeout=300)
        return r.returncode, r.stdout, r.stderr

    def start_hook(self, ccg, action):
        """起一个钩子进程、不喂负载也不等它：返回进程对象，标准输入输出
        都是管道（并发的用例要先让所有进程都走到读标准输入那一步）。"""
        return subprocess.Popen(
            self.hook_args(ccg, action), stdin=subprocess.PIPE,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=self.env(),
            cwd=self.src)

    def run_hook(self, ccg, action, payload, extra_env=None):
        """跑一次钩子：负载是对象；返回（退出码、标准输出字节、标准错误、
        墙钟毫秒，从发起创建进程到进程退出）。"""
        body = json.dumps(payload).encode("utf-8")
        t0 = time.perf_counter()
        r = subprocess.run(
            self.hook_args(ccg, action), input=body, capture_output=True,
            env=self.env(extra_env), cwd=self.src, timeout=90)
        ms = (time.perf_counter() - t0) * 1000.0
        return r.returncode, r.stdout, r.stderr, ms

    def run_status(self, ccg):
        """跑一次状态命令，返回（退出码、解析成对象的标准输出或空、标准
        错误）。"""
        args = [ccg, "hook", "status", "--project", "--json",
                "-o", self.layout, "--config", self.config]
        r = subprocess.run(
            args, input=b"", capture_output=True, env=self.env(),
            cwd=self.src, timeout=90)
        try:
            doc = json.loads(r.stdout.decode("utf-8", errors="replace"))
        except ValueError:
            doc = None
        return r.returncode, doc, r.stderr


def payload_bytes(payload):
    return json.dumps(payload).encode("utf-8")


def feed(proc, body):
    """把负载写进一个已经起好的钩子进程并关掉它的标准输入（它读完空管
    道才往下走）；不等它。"""
    proc.stdin.write(body)
    proc.stdin.flush()
    proc.stdin.close()


def sandbox_ccg_count(work):
    """沙盒布局下还有没有 ccg 进程在跑（脱离出去的更新与排空）。只数
    命令行里带沙盒路径的。"""
    if sys.platform.startswith("linux"):
        root = os.fsencode(os.path.abspath(work))
        count = 0
        for pid in os.listdir("/proc"):
            if not pid.isdigit():
                continue
            try:
                with open(f"/proc/{pid}/cmdline", "rb") as f:
                    args = f.read().split(b"\0")
            except (FileNotFoundError, ProcessLookupError, PermissionError):
                continue  # 进程已退出，或属于其他用户
            if os.path.basename(args[0]) == b"ccg" and any(
                    arg == root or arg.startswith(root + b"/") for arg in args[1:]):
                count += 1
        return count
    query = ("(Get-CimInstance Win32_Process -Filter \"Name='ccg.exe'\" | "
             "Where-Object { $_.CommandLine -like '*" + work + "*' } | "
             "Measure-Object).Count")
    out = subprocess.run(
        ["powershell", "-NoProfile", "-Command", query],
        capture_output=True, text=True, timeout=60).stdout.strip()
    try:
        return int(out)
    except ValueError:
        return -1


def wait_sandbox_quiet(work, limit_s=40):
    deadline = time.time() + limit_s
    while time.time() < deadline:
        if sandbox_ccg_count(work) == 0:
            return True
        time.sleep(1)
    return False


def finish_work(work, failures):
    """闸门收尾：等沙盒里脱离出去的子进程结束再删工作目录；有失败时留着
    现场供查看。"""
    wait_sandbox_quiet(os.path.abspath(work), 30)
    if failures:
        print("work dir kept for inspection: %s" % os.path.abspath(work))
    else:
        shutil.rmtree(work, ignore_errors=True)


def run_cases(cases, sandbox, ccg, repo, work, names=None, extra_args=()):
    """逐个跑一张用例表（两个闸门共用）：每个用例自己的沙盒目录、现场索
    引；一个失败不挡下一个。sandbox 是沙盒类；用例函数按 (box, ccg,
    *extra_args) 调。返回（用例名、是否通过）的清单。"""
    fixture = os.path.join(repo, FIXTURE_REL)
    results = []
    for name, title, fn in cases:
        if names and name not in names:
            continue
        box = sandbox(os.path.join(work, name), fixture, "t")
        started = time.perf_counter()
        ok, detail = True, ""
        try:
            box.fresh()
            rc, out, err = box.index(ccg)
            if rc != 0 or "failed: 0" not in out:
                raise GateFailure("sandbox index failed (rc=%s):\n%s\n%s"
                                  % (rc, out, err))
            fn(box, ccg, *extra_args)
        except GateFailure as exc:
            ok, detail = False, str(exc)
        except Exception:
            ok, detail = False, traceback.format_exc()
        finally:
            if not wait_sandbox_quiet(box.root, 30):
                print("   note: ccg processes of %s still running"
                      % (box.root,))
        ms = (time.perf_counter() - started) * 1000.0
        print("[%s] %s  %s  (%.1f ms)"
              % (name, "ok" if ok else "FAIL", title, ms))
        if detail:
            for line in detail.splitlines():
                print("   " + line)
        results.append((name, ok))
    return results


def select_cases(script, cases, cmd, extra):
    """闸门入口共用的子命令解析（两个闸门共用）：all 跑全部，case 只跑点
    名的。返回（点名的用例名清单，None 表示全部；用法出错时要打印的两行
    说明，None 表示没错）。"""
    known = [name for name, _, _ in cases]
    if cmd == "case":
        if extra:
            unknown = [n for n in extra if n not in known]
            if not unknown:
                return list(extra), None
            error = "unknown case name(s): %s" % ", ".join(unknown)
        else:
            error = "the case subcommand needs case names"
    elif cmd == "all" and not extra:
        return None, None
    else:
        error = "unknown subcommand %r" % cmd
    return None, "%s: %s\ncases: %s" % (script, error, ", ".join(known))


# ---------------------------------------------------------------- 造行

def remove_hook_db(path):
    for suffix in ("", "-journal"):
        try:
            os.remove(path + suffix)
        except FileNotFoundError:
            pass


def create_hook_db(path):
    """按 ccg 的表结构建一个空的钩子库（结构版本号 1、库代号一行）。"""
    remove_hook_db(path)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    con = sqlite3.connect(path, isolation_level=None)
    try:
        con.executescript(HOOK_DB_DDL)
        con.execute(
            "INSERT INTO hook_meta(key, value) VALUES ('epoch', ?)",
            ("py-%016x" % now_ms(),))
    finally:
        con.close()


def open_hook_db(path):
    """用 Python 自带的 sqlite3 模块按读写打开（自动提交模式）。"""
    con = sqlite3.connect(path, isolation_level=None)
    con.execute("PRAGMA busy_timeout = 1000")
    return con


def insert_entry(
        con, norm, display, written_ms, need_queue=False, state=0,
        claimed_ms=None, claimant=None, have_line=True, line=1, nlines=1,
        comment_only=False):
    """往记录表里写一行，带回它的编号。"""
    cur = con.execute(
        "INSERT INTO digest_entry(norm, path, have_line, line, nlines, "
        "comment_only, need_queue, state, written_ms, claimed_ms, claimant) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
        (norm, display, int(have_line), max(line, 1) if have_line else 1,
         max(nlines, 1) if have_line else 1, int(comment_only),
         int(need_queue), state, written_ms, claimed_ms, claimant))
    return cur.lastrowid


def insert_delivery(con, ts_ms, source="pretooluse"):
    """往投递记录表里写一行，带回它的编号。"""
    return con.execute(
        "INSERT INTO digest_delivery(source, ts_ms) VALUES (?, ?)",
        (source, ts_ms)).lastrowid


def insert_rows(path, records, src):
    """按先后把金标记录写进钩子库。清单不带写入时刻，这里取当前时刻
    （录制记录里的时刻只是排序用的假值，照抄会被二十四小时老化立刻删
    掉）；规范化路径里的沙盒占位符换成真实的源码目录；行号与行数钳到不
    小于 1，没有行号的记成行号 1、行数 1。"""
    con = open_hook_db(path)
    try:
        stamp = now_ms()
        for rec in records:
            insert_entry(
                con, rec["norm"].replace("{SRC}", forward(src)),
                rec["path"], stamp,
                need_queue=bool(rec.get("need_queue")),
                have_line=bool(rec.get("have_line")),
                line=int(rec.get("line") or 0),
                nlines=int(rec.get("nlines") or 0),
                comment_only=bool(rec.get("comment_only")))
    finally:
        con.close()


def read_rows(path, sql, params=()):
    """直接从钩子库里读行（字典列表）。断言存储状态以状态命令为准，这里
    只在状态命令看不到的地方用：行号、标记、认领者、投递记录。"""
    con = open_hook_db(path)
    try:
        cur = con.execute(sql, params)
        names = [d[0] for d in cur.description]
        return [dict(zip(names, row)) for row in cur.fetchall()]
    finally:
        con.close()


def ghost(box, stem):
    """一个不在语料里的源码文件：规范化路径落在沙盒源码目录下、文件并不
    存在；返回（规范化路径、展示路径）。"""
    return forward(os.path.join(box.src, stem + ".cpp")), stem + ".cpp"


def put_ghost(box, stem, need_queue=False):
    """往沙盒的钩子库里写一条待处理的记录（不在语料里的文件），带回它
    的编号。"""
    con = open_hook_db(box.hook_db())
    try:
        norm, display = ghost(box, stem)
        return insert_entry(con, norm, display, now_ms(),
                            need_queue=need_queue)
    finally:
        con.close()


def claimant_token(pid):
    return "pid:%d:t0:n0" % pid


def file_hash(path):
    with open(path, "rb") as handle:
        return hashlib.sha256(handle.read()).hexdigest()


# ---------------------------------------------------------------- 断言

def envelopes(raw):
    """标准输出里的信封：按 JSON 解析，带 hookSpecificOutput 的对象算一
    个；空输出或不是 JSON 时是空清单。"""
    if not raw.strip():
        return []
    try:
        doc = json.loads(raw.decode("utf-8", errors="replace"))
    except ValueError:
        return []
    out = doc.get("hookSpecificOutput") if isinstance(doc, dict) else None
    return [out] if isinstance(out, dict) else []


def context_of(envelope):
    return envelope.get("additionalContext", "")


def one_envelope(raw, label, event=None):
    """标准输出里恰好一个信封（事件名可选核对）；返回它的注入文本。"""
    found = envelopes(raw)
    check(len(found) == 1,
          "%s: expected exactly one envelope, saw %d; output:\n%r"
          % (label, len(found), raw[:600]))
    if event is not None:
        check(found[0].get("hookEventName") == event,
              "%s: envelope event is %r, expected %r"
              % (label, found[0].get("hookEventName"), event))
    return context_of(found[0])


def clipped(err):
    return err.decode("utf-8", errors="replace")[:600]


def expect_silent(rc, out, err, label, stderr_empty=False):
    """静默出口：退出码 0、标准输出为空；stderr_empty 为真时标准错误也
    必须为空（钩子库出错时规则是不向标准错误打印）。"""
    check(rc == 0, "%s: exit code %d, stderr:\n%s" % (label, rc, clipped(err)))
    check(out.strip() == b"", "%s: expected zero stdout, saw:\n%r"
          % (label, out[:600]))
    if stderr_empty:
        check(err.strip() == b"", "%s: expected empty stderr, saw:\n%s"
              % (label, clipped(err)))


def digest_counts(box, ccg):
    rc, doc, err = box.run_status(ccg)
    check(rc == 0, "status: exit code %d, stderr:\n%s" % (rc, clipped(err)))
    check(isinstance(doc, dict), "status: output is not JSON:\n%r"
          % (clipped(err),))
    digest = doc.get("digest")
    check(isinstance(digest, dict), "status: no digest node:\n%r" % (doc,))
    return digest


def expect_counts(box, ccg, label, pending=None, claimed=None, need_drain=None,
                  flushes=None):
    """状态命令的摘要节点计数：给出期望的几项必须相等；库文件路径必须
    就是沙盒里的钩子库。"""
    digest = digest_counts(box, ccg)
    check(same_path(str(digest.get("db")), box.hook_db()),
          "%s: digest.db is %r, expected the sandbox hook database %r"
          % (label, digest.get("db"), box.hook_db()))
    wanted = (("pending", pending), ("claimed", claimed),
              ("needDrain", need_drain), ("preToolUseFlushes", flushes))
    for key, want in wanted:
        if want is not None:
            check(digest.get(key) == want,
                  "%s: digest.%s is %r, expected %r"
                  % (label, key, digest.get(key), want))
    return digest


# ---------------------------------------------------------------- 进程

DETACHED_FLAGS = 0
if os.name == "nt":
    DETACHED_FLAGS = (getattr(subprocess, "DETACHED_PROCESS", 0)
                      | getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0))


def spawn_detached(args, cwd, env):
    """脱离地起一个进程：没有控制台、不继承任何标准句柄，闸门自己的输
    出管道不会被它撑住。"""
    if os.name == "nt":
        return subprocess.Popen(
            args, cwd=cwd, env=env, stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            creationflags=DETACHED_FLAGS, close_fds=True)
    return subprocess.Popen(
        args, cwd=cwd, env=env, stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        start_new_session=True, close_fds=True)


def kill_quietly(proc):
    """杀掉一个脱离的进程并等它退出（已经退出的就什么都不做）。"""
    if proc.poll() is None:
        proc.kill()
    proc.wait(30)


def wait_for_file(path, limit_s=30):
    deadline = time.time() + limit_s
    while time.time() < deadline:
        if os.path.isfile(path):
            return True
        time.sleep(0.1)
    return False


def start_lock_holder(box, ccg):
    """脱离地起一个持有主库活租约与写锁的更新（既有的测试注入），等到标
    记出现为止：标记是在写事务开出来之后写的，它一出现两样都已到手。
    持有者睡满 HOLD_MS 毫秒后自己回滚退出。"""
    marker = os.path.join(box.root, "holder.marker")
    if os.path.exists(marker):
        os.remove(marker)
    env = box.env({HOLD_LOCK_ENV: str(HOLD_MS), CLAIM_MARKER_ENV: marker})
    proc = spawn_detached(
        [ccg, "update", "--drain", "--json",
         "-o", box.layout, "--config", box.config],
        box.root, env)
    if not wait_for_file(marker):
        kill_quietly(proc)
        raise GateFailure("the lock holder never claimed (no marker at %s)"
                          % marker)
    return proc


def stop_holder(proc):
    """等持有者按自己的时限退出；等不到才杀（它死后租约按进程号探活失
    效，写锁随进程消失）。"""
    deadline = time.time() + HOLD_MS / 1000.0 + 20.0
    while proc.poll() is None and time.time() < deadline:
        time.sleep(0.1)
    kill_quietly(proc)


def process_alive(pid):
    """一个进程号是不是还活着，口径与 ccg 的进程探活相同（Windows：打
    开进程、查退出码；其余平台：发零号信号）。"""
    if os.name != "nt":
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return False
        except PermissionError:
            return True
        return True
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.OpenProcess.argtypes = [ctypes.c_ulong, ctypes.c_int,
                                     ctypes.c_ulong]
    kernel32.OpenProcess.restype = ctypes.c_void_p
    kernel32.GetExitCodeProcess.argtypes = [ctypes.c_void_p,
                                            ctypes.POINTER(ctypes.c_ulong)]
    kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
    # PROCESS_QUERY_LIMITED_INFORMATION；ERROR_ACCESS_DENIED 等于 5；
    # STILL_ACTIVE 等于 259。
    handle = kernel32.OpenProcess(0x1000, 0, pid)
    if not handle:
        return ctypes.get_last_error() == 5
    code = ctypes.c_ulong()
    kernel32.GetExitCodeProcess(handle, ctypes.byref(code))
    kernel32.CloseHandle(handle)
    return code.value == 259


def dead_pid():
    """一个已经退出的进程号：起一个立刻退出的子进程取它的号，并核对它
    确实不活着（被别的进程重用就再取一个）。"""
    for _ in range(8):
        child = subprocess.Popen(
            [sys.executable, "-I", "-c", "pass"], stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL)
        child.wait(30)
        if not process_alive(child.pid):
            return child.pid
    raise GateFailure("could not obtain a process id that is not alive")


def child_hold(db, ready):
    """子进程一侧（内部子命令）：在钩子库上开一个写事务、把已有的行改
    成已认领、再建一张垫表往里灌大行，直到日志文件里落了页（提交进行到
    一半的样子），写就绪标记后停住，等父进程把它杀掉。页缓存压到最小，
    几行就得把页写回数据库文件。"""
    con = sqlite3.connect(db, isolation_level=None)
    try:
        con.execute("PRAGMA busy_timeout = 2000")
        con.execute("PRAGMA cache_size = 4")
        con.execute("BEGIN IMMEDIATE")
        con.execute("UPDATE digest_entry SET state = 1, "
                    "claimant = 'pid:1:t0:n0', claimed_ms = 1")
        con.execute("CREATE TABLE pad(v)")
        blob = "p" * 4000
        spilled = False
        for _ in range(800):
            con.execute("INSERT INTO pad(v) VALUES (?)", (blob,))
            try:
                size = os.path.getsize(db + "-journal")
            except OSError:
                size = 0
            if size > 512:
                spilled = True
                break
        # 标记先写临时名再原子改名：父进程见到标记时内容一定完整。
        with open(ready + ".tmp", "w") as handle:
            handle.write("spilled\n" if spilled else "no-spill\n")
        os.replace(ready + ".tmp", ready)
        time.sleep(30)
    finally:
        con.close()


def wait_for_queue(box, path, proc, limit_s=15):
    """等主库的队列表里出现某个路径（脱离的更新可能随后把它取走，所以
    只问"出现过没有"：见到就返回真）；钩子进程先退出则返回假。"""
    con = sqlite3.connect(box.main_db(), isolation_level=None)
    try:
        con.execute("PRAGMA busy_timeout = 1000")
        deadline = time.time() + limit_s
        while time.time() < deadline:
            rows = con.execute("SELECT path FROM pending_updates").fetchall()
            if any(same_path(row[0], path) for row in rows):
                return True
            if proc.poll() is not None:
                return False
            time.sleep(0.003)
        return False
    finally:
        con.close()


# ---------------------------------------------------------------- 负载

def ups_payload():
    return {"hook_event_name": "UserPromptSubmit", "prompt": "go"}


def session_payload():
    return {"hook_event_name": "SessionStart", "source": "startup"}


def read_payload(path):
    return {"hook_event_name": "PreToolUse", "tool_name": "Read",
            "tool_input": {"file_path": path}}


def grep_payload(pattern):
    return {"hook_event_name": "PreToolUse", "tool_name": "Grep",
            "tool_input": {"pattern": pattern}}


def bash_payload(command):
    return {"hook_event_name": "PreToolUse", "tool_name": "Bash",
            "tool_input": {"command": command, "description": "List files"}}


def glob_payload(pattern):
    return {"hook_event_name": "PreToolUse", "tool_name": "Glob",
            "tool_input": {"pattern": pattern}}


def edit_payload(path, new_string):
    return {"hook_event_name": "PostToolUse", "tool_name": "Edit",
            "tool_input": {"file_path": path,
                           "old_string": "int hj_fast_old() { return 7; }",
                           "new_string": new_string}}


FAST_EDIT = "int hj_fast() { return 7; }"


def fast_path_edit(box, ccg):
    """编辑后钩子走快速路径的一次编辑：先给 circle.cpp 追加一行，再以
    Edit 载体跑一次。调用方负责先让活租约在场（没有活租约时不走快速路
    径，也就不往钩子库写记录）。"""
    circle = os.path.join(box.src, "circle.cpp")
    with open(circle, "a", encoding="utf-8") as handle:
        handle.write("\n" + FAST_EDIT + "\n")
    return box.run_hook(ccg, "posttooluse", edit_payload(circle, FAST_EDIT))


# ---------------------------------------------------------------- 比对

def flat(doc, prefix=""):
    out = {}
    if isinstance(doc, dict):
        for k, v in doc.items():
            out.update(flat(v, prefix + k + "."))
    elif isinstance(doc, list):
        for i, v in enumerate(doc):
            out.update(flat(v, prefix + str(i) + "."))
    else:
        out[prefix[:-1]] = doc
    return out


def flat_diffs(want, got, prefix=""):
    """两个对象拍平后逐键比，返回差异清单（每条带前缀）。"""
    wf, gf = flat(want), flat(got)
    return ["%s%s: expected %r got %r" % (prefix, k, wf.get(k), gf.get(k))
            for k in sorted(set(wf) | set(gf)) if wf.get(k) != gf.get(k)]


def digest_part(raw):
    text = raw.decode("utf-8", errors="replace")
    pos = text.find(DIGEST_MARK)
    if pos < 0:
        return None, text
    return text[pos:], text[:pos]


# 状态输出里随时间变化的两个字段：只核对形状（进程号、时刻、时长每次运
# 行都不同）。
VOLATILE = {
    "lastRun": {"tsMs": int, "reason": str, "actorPid": int, "detail": str},
    "running": {"tsMs": int, "actorPid": int, "detail": str},
}

# 录制金标之后规格表加宽了：工具失败事件是新增的登记项，状态输出按事件
# 列的登记清单因此比金标多出一项。它与搜索后事件由同一次安装写进同一份
# 设置文件、各一条，条数必须相同。
LATE_EVENT = "PostToolUseFailure"
LATE_EVENT_SIBLING = "PostToolUse"


def strip_late_event(want, got):
    """期望里还没有录制之后新增的那个事件登记项时，从实际输出里把它摘掉
    （之后的逐键比对就不再看见它）；摘之前核对它恰好一项、条数与搜索后事
    件相同。期望里已经有它（清单是加宽之后录的）就什么都不动，逐键比对。
    返回差异清单。"""
    w, g = want.get("entries"), got.get("entries")
    if not isinstance(w, list) or not isinstance(g, list):
        return []
    if any(isinstance(e, dict) and e.get("event") == LATE_EVENT for e in w):
        return []
    late = [e for e in g
            if isinstance(e, dict) and e.get("event") == LATE_EVENT]
    if not late:
        return []
    counts = {e.get("event"): e.get("entries")
              for e in g if isinstance(e, dict)}
    diffs = []
    sibling_count = counts.get(LATE_EVENT_SIBLING)
    if len(late) != 1 or late[0].get("entries") != sibling_count:
        diffs.append(
            "entries: the %s registration is %r, expected exactly one with "
            "the same count as %s (%r)"
            % (LATE_EVENT, late, LATE_EVENT_SIBLING, sibling_count))
    got["entries"] = [e for e in g
                      if not (isinstance(e, dict)
                              and e.get("event") == LATE_EVENT)]
    return diffs


def compare_status(want, got, hook_db):
    """状态输出按字段比。期望来自旧的可执行文件（清单整理时已去掉它报的
    摘要目录字段），实际的摘要节点必须报钩子库文件；录制之后新增的事件登
    记项核对形状后摘掉；带进程号、时刻、时长的字段只核对形状；其余字段必
    须相等。返回差异清单。"""
    diffs = []
    want_digest = want.pop("digest", None)
    got_digest = got.pop("digest", None)
    if want_digest is None or got_digest is None:
        diffs.append("digest node presence differs (want=%s got=%s)"
                     % (want_digest is not None, got_digest is not None))
    else:
        got_db = got_digest.pop("db", None)
        if not isinstance(got_db, str) or not forward(got_db).endswith(
                "/" + HOOK_DB_NAME):
            diffs.append("digest.db is not the hook database path: %r"
                         % (got_db,))
        elif not same_path(got_db, hook_db):
            diffs.append("digest.db %r is not the sandbox hook database %r"
                         % (got_db, hook_db))
        for name, fields in VOLATILE.items():
            wv = want_digest.pop(name, None)
            gv = got_digest.pop(name, None)
            if wv is None and gv is None:
                continue
            if wv is None or gv is None or not isinstance(wv, dict):
                diffs.append("digest.%s presence differs (want=%r got=%r)"
                             % (name, wv, gv))
                continue
            if set(wv) != set(gv):
                diffs.append("digest.%s keys differ (want=%r got=%r)"
                             % (name, sorted(wv), sorted(gv)))
            for key, kind in fields.items():
                if key in gv and not isinstance(gv[key], kind):
                    diffs.append("digest.%s.%s has unexpected shape: %r"
                                 % (name, key, gv[key]))
    diffs.extend(flat_diffs(want_digest, got_digest, "digest."))
    diffs.extend(strip_late_event(want, got))
    diffs.extend(flat_diffs(want, got))
    return diffs


def subst_payload(payload, src):
    text = json.dumps(payload, ensure_ascii=False)
    return json.loads(text.replace("{SRC}", forward(src)))


# ---------------------------------------------------------------- 金标重放

def prepare_store(item, box):
    """录制时每次钩子调用之前都把存放处清空重写。"""
    create_hook_db(box.hook_db())
    insert_rows(box.hook_db(), item["records"], box.src)


def replay_item(item, box, ccg, hook_db):
    """重放一项并比对，返回结果字典。"""
    tag, kind = item["tag"], item["kind"]
    res = {"tag": tag, "kind": kind, "label": item["label"], "ok": True,
           "diffs": []}
    if kind == "status":
        rc, doc, err = box.run_status(ccg)
        res["rc"] = rc
        if doc is None:
            res["diffs"].append("status output is not JSON: %r" % (err,))
        else:
            want = json.loads(item["expect"])
            res["diffs"] = compare_status(want, doc, hook_db)
        return res
    if tag in APPEND_BEFORE:
        circle = os.path.join(box.src, "circle.cpp")
        with open(circle, "a", encoding="utf-8") as f:
            f.write(APPEND_BEFORE[tag])
    payload = subst_payload(item["payload"], box.src)
    rc, out, err, ms = box.run_hook(ccg, item["action"], payload)
    if tag == KEEP_STORE:
        # 排空可能还要一两秒：录制时也是轮询到某一次有报告为止。
        for _ in range(15):
            if out:
                break
            time.sleep(1)
            rc, out, err, ms = box.run_hook(ccg, item["action"], payload)
    res["rc"] = rc
    res["ms"] = ms
    want_raw = item["expect"].encode("utf-8")
    # 样本来自 Windows。只转换结尾的行分隔符，JSON 正文仍逐字节比较。
    if os.name != "nt" and want_raw.endswith(b"\r\n"):
        want_raw = want_raw[:-2] + b"\n"
    if item["compare"] == "digest":
        want_dig, _ = digest_part(want_raw)
        got_dig, got_head = digest_part(out)
        res["head"] = got_head
        res["stderr"] = err.decode("utf-8", errors="replace")
        if want_dig != got_dig:
            res["diffs"].append("digest part differs")
            res["want_digest"] = want_dig
            res["got_digest"] = got_dig
    elif want_raw != out:
        res["diffs"].append("stdout differs")
        res["want_stdout"] = want_raw.decode("utf-8")
        res["got_stdout"] = out.decode("utf-8", errors="replace")
    # 第一次带标记的提示会脱离派生一次排空；编辑后钩子会脱离派生一次更
    # 新：等它们结束再往下走，与录制时一样。
    if tag in WAIT_QUIET_AFTER:
        res["quiet"] = wait_sandbox_quiet(box.root)
    return res


def golden(ccg, repo, work, manifest_path=None):
    """按录制的先后重放金标清单并比对。返回（是否全部相同，逐项结果）。"""
    path = manifest_path or os.path.join(repo, MANIFEST_REL)
    with open(path, encoding="utf-8") as f:
        items = json.load(f)["items"]
    box = Sandbox(work, os.path.join(repo, FIXTURE_REL), "t")
    box.fresh()
    rc, out, err = box.index(ccg)
    if rc != 0 or "failed: 0" not in out:
        raise RuntimeError("sandbox index failed (rc=%s):\n%s\n%s"
                           % (rc, out, err))
    hook_db = box.hook_db()
    results = []
    ok_all = True
    prepared = set()
    for i, item in enumerate(items):
        if item["tag"] in STATUS_AFTER_RECORDS:
            prepare_store(items[i + 1], box)
            prepared.add(items[i + 1]["tag"])
        elif (item["kind"] == "hook" and item["tag"] != KEEP_STORE
                and item["tag"] not in prepared):
            prepare_store(item, box)
        res = replay_item(item, box, ccg, hook_db)
        if res["diffs"]:
            res["ok"] = False
            ok_all = False
        results.append(res)
        print_report(res)
    return ok_all, results


def print_report(res):
    if res["kind"] == "status":
        print("[%s] status ok=%s rc=%s" % (res["tag"], res["ok"], res["rc"]))
    else:
        print("[%s] hook ok=%s rc=%s ms=%.1f" % (res["tag"], res["ok"],
                                                 res["rc"], res.get("ms", 0.0)))
        for key in ("head", "stderr"):
            if res.get(key):
                print("   %s: %r" % (key, res[key]))
    for d in res["diffs"]:
        print("   DIFF %s" % d)
    for key in ("want_digest", "got_digest", "want_stdout", "got_stdout"):
        if key in res:
            print("   %s: %r" % (key, res[key]))


# ---------------------------------------------------------------- 入口

def run_golden(ccg, repo, work, manifest_path=None):
    """跑一遍金标重放并打印结论；返回是否全部相同。沙盒索引失败这类
    中途抛出的错也算失败（闸门失败，不是跳过）。"""
    try:
        ok, _ = golden(ccg, repo, work, manifest_path)
    except (RuntimeError, OSError, ValueError, sqlite3.Error) as exc:
        print("golden replay could not run: %s" % exc)
        ok = False
    print("RESULT:", "ALL SAME" if ok else "DIFFERENCES")
    return ok


def main(argv):
    """金标重放的入口：golden <ccg.exe> <仓库根> <工作目录> [清单]。闸门
    的用例与总入口在同目录的 hook_journal_cases.py。"""
    if len(argv) < 5 or argv[1] != "golden":
        print(__doc__.strip())
        return 2
    # 多出来的一项是清单路径（缺省用仓库里的夹具清单）。
    manifest = argv[5] if len(argv) > 5 else None
    failures = 0
    try:
        failures += 0 if run_golden(argv[2], argv[3], argv[4], manifest) else 1
    finally:
        finish_work(argv[4], failures)
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
