#!/usr/bin/env python3
"""PreToolUse injection byte-lock gate.

Runs the REAL `ccg hook pretooluse` processor against a fixture database
that the caller (tests/injection-bytelock.cmake) just built inside the
work directory from the committed corpus sources
(tests/fixtures/injection/corpus), and asserts the rendered
additionalContext is byte-identical to the expectations locked in
tests/fixtures/injection/byte-lock.json. Only the corpus sources and
the locked bytes live in this repository; the database itself is
rebuilt on every run, so the gate is fully machine-independent.

Lock forms covered by the manifest entries:
  * unique qualified name -> five-line fact block (identity, def
    coordinate, same-name disambiguation, callers, dispatch tier);
  * bare ambiguous name -> candidate list ("mode": "list");
  * bare ambiguous name + path filter -> collapses the ambiguity and
    must reproduce the unique five-line branch byte-for-byte;
  * restricted-regex pattern ("mode": "regex" / "envelope"): a
    full match on exactly one symbol name -> the five-line branch;
    more matching names than the list cap -> the graded envelope
    (hit total, the lexicographically smallest names that can be
    re-queried verbatim, one narrowing hint; exact match required,
    since the head selection does not depend on database insertion
    order);
  * restricted-regex second layer ("mode": "regex-partial" /
    "regex-partial-list" / "regex-partial-envelope"): a pattern with
    no full match is re-scanned for fragments inside the names; the
    hits take the same three exits as above (five-line branch,
    multi-term list, graded envelope);
  * a pattern carrying non-ASCII bytes inside a comment group
    ("regex-cjk-comment"): the engine compiles patterns byte-wise, so
    the comment is just a byte run and the pattern hits the same name
    as "regex-unique"; it proves the pattern comes back byte for byte
    from its round trip through the hook journal and the lookup
    worker;
  * names the engine cannot settle within its step limit are left
    out of the hits and their count is disclosed on every exit (the
    "-undetermined" entries).

Every entry whose mode is one of the regex modes ("regex", "envelope",
"regex-partial", "regex-partial-list", "regex-partial-envelope") takes
the restricted regex path, which
runs in TWO shapes when the payload carries a tool call id: the
launcher shape (the hook writes the request into the hook journal,
spawns a lookup worker process, waits for it, then claims and injects
its result) and the in-place shape (the lookup worker switched off,
the hook answers in one process). Each regex entry is run through both
shapes and both outputs must equal the locked bytes, so the launcher
shape can never change a single byte of the injected text. The three
identifier-chain entries (no mode) and the list entry never take the
regex path and run once.

The raw stdout bytes are asserted too: an answer is exactly one line
ending in the platform line terminator, and no other line break may
appear anywhere in it (the newlines inside the context travel as JSON
escapes).

Fallback semantics for five-line entries (no mode, or mode "regex" or
"regex-partial"): when a qualified-name query renders as a candidate
list instead (the symbol's same-name family grew beyond one), the
entry still passes softly as LIST when the rendered list carries the
locked symbol's qualified name and def coordinate. List-mode,
envelope-mode and path-narrowed entries always require an exact byte
match.

Set CCG_BYTELOCK_REGEN=1 to rewrite the manifest's expect fields with
the live output of the in-place shape (the reviewed way to re-lock
after an intentional format change); the launcher shape is never used
for re-locking, it only has to reproduce the same bytes. See the
README beside the manifest.

  python -I injection_bytelock.py <ccg.exe> <repo-root> <work-dir>
"""
import json
import os
import subprocess
import sys

MANIFEST_REL = "tests/fixtures/injection/byte-lock.json"
LIST_HEAD = '" matches '

# 走受限正则路径的条目：mode 取这几个值之一。没有 mode 的三条是标识符
# 链查询，mode 为 list 的那条也是，它们不经启动器，只跑一遍。
REGEX_MODES = ("regex", "envelope", "regex-partial", "regex-partial-list",
               "regex-partial-envelope")

# 回到单进程的关闭开关（"0" 关）与启动器的等待上限（毫秒）。
WORKER_SWITCH = "CCG_PRETOOLUSE_LOOKUP_WORKER"
LAUNCH_WAIT = "CCG_HOOK_LOOKUP_WAIT_MS"
# 启动器那一遍把等待上限放大：机器有负载时工作进程偶尔慢过默认的 300
# 毫秒就会脱离，期望的输出会变成空。
WIDE_WAIT_MS = "5000"

# 原始标准输出里的行结束符：Windows 文本模式是回车加换行，其余平台只有
# 换行。
EOL = b"\r\n" if os.name == "nt" else b"\n"
CR_COUNT = 1 if os.name == "nt" else 0


def qualified_of(want):
    """Identity line's qualified name: `[ccg] A::b(params) — ...` -> A::b."""
    first = want.split("\n", 1)[0]
    body = first[len("[ccg] "):]
    return body.split("(", 1)[0]


def def_at_of(want):
    """Definition coordinate as a list-entry suffix: `@file:line`."""
    for line in want.split("\n"):
        if line.startswith("[ccg] def: "):
            coord = line[len("[ccg] def: "):].rsplit(":", 1)[0]
            return "@" + coord
    raise AssertionError("no def line in locked output")


def run_hook(ccg, work_dir, env, tool_use_id, pattern, path=None):
    """跑一次搜索前钩子：负载带会话编号与工具调用编号（编号按条目拼，
    确定性）。返回（原始标准输出字节、解析出的注入文本或空串）。"""
    tool_input = {"pattern": pattern, "output_mode": "content"}
    if path is not None:
        tool_input["path"] = path
    payload = json.dumps({
        "session_id": "bytelock-session",
        "hook_event_name": "PreToolUse",
        "tool_name": "Grep",
        "tool_use_id": tool_use_id,
        "tool_input": tool_input,
    })
    proc = subprocess.run(
        [ccg, "hook", "pretooluse"], input=payload.encode("utf-8"),
        capture_output=True, cwd=work_dir, env=env)
    stdout = proc.stdout
    if not stdout.strip():
        return stdout, ""
    doc = json.loads(stdout.decode("utf-8"))
    return stdout, doc["hookSpecificOutput"]["additionalContext"]


def check_line_breaks(label, shape, stdout):
    """一份非空的应答恰好是一行：以平台的行结束符收尾，整份输出里行结
    束符各只出现一次。"""
    ok = (stdout.endswith(EOL) and stdout.count(b"\r") == CR_COUNT
          and stdout.count(b"\n") == 1)
    if not ok:
        return ("%s [%s]: raw stdout is not exactly one line: %d CR, %d LF, "
                "tail %r" % (label, shape, stdout.count(b"\r"),
                             stdout.count(b"\n"), stdout[-12:]))
    return None


def passes_softly(entry, got, want):
    """清单族回退：五行块条目（无 mode，或 mode 为 regex /
    regex-partial）渲染成候选清单（同名族变大）时，锁定符号的限定名与
    def 坐标仍在清单里即软通过（清单、信封与路径收窄条目必须逐字节相
    等）。"""
    return (entry.get("mode") in (None, "regex", "regex-partial")
            and "path" not in entry
            and LIST_HEAD in got and got.startswith("[ccg] \"")
            and qualified_of(want) in got and def_at_of(want) in got)


def regen(ccg, work, env, doc):
    """重锁：每条只跑原地路径（关闭开关），把现场输出写回 expect；任何
    一条渲染为空就拒绝写盘。返回失败条目的清单。"""
    failures = []
    for index, entry in enumerate(doc["entries"]):
        label = entry["id"]
        shown = entry["pattern"] + (
            " @" + entry["path"] if "path" in entry else "")
        shape_env = dict(env)
        shape_env[WORKER_SWITCH] = "0"
        stdout, got = run_hook(ccg, work, shape_env, "bytelock-regen-%02d"
                               % index, entry["pattern"], entry.get("path"))
        if not got:
            print("%-16s %-46s REGEN REFUSED (empty render)"
                  % (label, shown))
            failures.append(label)
            continue
        broken = check_line_breaks(label, "in-place", stdout)
        if broken:
            print(broken)
            failures.append(label)
            continue
        entry["expect"] = got
        print("%-16s %-46s REGENERATED (%d B)"
              % (label, shown, len(got.encode("utf-8"))))
    return failures


def verify(ccg, work, env, doc):
    """逐条核对：带 mode 的条目跑启动器与原地两条路，其余条目跑一遍；返
    回失败条目的清单。"""
    failures = []
    for index, entry in enumerate(doc["entries"]):
        label = entry["id"]
        shown = entry["pattern"] + (
            " @" + entry["path"] if "path" in entry else "")
        want = entry["expect"]
        tool_use_id = "bytelock-%02d" % index
        if entry.get("mode") in REGEX_MODES:
            shapes = [("launcher", {WORKER_SWITCH: "1",
                                    LAUNCH_WAIT: WIDE_WAIT_MS}),
                      ("in-place", {WORKER_SWITCH: "0"})]
        else:
            shapes = [("in-place", {})]
        failed = False
        verdict = "IDENTICAL"
        for shape, pins in shapes:
            shape_env = dict(env)
            shape_env.update(pins)
            stdout, got = run_hook(ccg, work, shape_env,
                                   tool_use_id + "-" + shape,
                                   entry["pattern"], entry.get("path"))
            if got == want or passes_softly(entry, got, want):
                broken = check_line_breaks(label, shape, stdout)
                if broken:
                    print(broken)
                    failed = True
                    verdict = "LINE BREAK"
                elif got != want and verdict == "IDENTICAL":
                    verdict = "LIST (family; locked def present)"
                continue
            failed = True
            verdict = "DIFF [%s]" % shape
            print("%-16s %-46s DIFF [%s]" % (label, shown, shape))
            print("  want %d B: %r" % (len(want.encode("utf-8")),
                                       want[:300]))
            print("  got  %d B: %r" % (len(got.encode("utf-8")),
                                       got[:300]))
        if failed:
            failures.append(label)
        else:
            print("%-16s %-46s %s%s" % (label, shown, verdict,
                                        "" if len(shapes) == 1
                                        else " (both shapes)"))
    return failures


def main():
    ccg, repo, work = sys.argv[1:4]
    manifest = os.path.join(repo, MANIFEST_REL)
    with open(manifest, encoding="utf-8") as handle:
        doc = json.load(handle)
    # 参考库由调用方（cmake 闸门）刚在工作目录里现场索引；
    # cwd=工作目录让 display_path 相对化（换机零漂移）。
    db_folder = os.path.join(work, ".ccg")
    env = dict(os.environ)
    env["CCG_DB"] = db_folder
    # 正则路径及其第二层显式开启：宿主环境残留的开关取值不得翻转
    # 正则条目。
    env["CCG_PRETOOLUSE_REGEX"] = "1"
    env["CCG_PRETOOLUSE_REGEX_PARTIAL"] = "1"
    # 宿主环境残留的启动器时限不得漏进闸门：两条路各自的取值由下面给。
    for key in (WORKER_SWITCH, LAUNCH_WAIT, "CCG_HOOK_LOOKUP_POST_WAIT_MS",
                "CCG_HOOK_LOOKUP_WORKER_BUDGET_MS",
                "CCG_HOOK_LOOKUP_POLL_MS", "CCG_HOOK_TEST_LOOKUP_WORKER"):
        env.pop(key, None)

    if os.environ.get("CCG_BYTELOCK_REGEN") == "1":
        failures = regen(ccg, work, env, doc)
        if failures:
            print("regeneration REFUSED for: %s (nothing written)"
                  % ", ".join(failures))
            return 1
        with open(manifest, "w", encoding="utf-8", newline="\n") as f:
            json.dump(doc, f, ensure_ascii=False, indent=2)
            f.write("\n")
        print("regenerated %d entry(ies) -> %s" % (len(doc["entries"]),
                                                   manifest))
        return 0

    failures = verify(ccg, work, env, doc)
    print("byte-lock: %d failure(s)" % len(failures))
    if failures:
        print("FAILED:", ", ".join(failures))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
