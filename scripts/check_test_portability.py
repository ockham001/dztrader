#!/usr/bin/env python3
"""
check_test_portability.py — 测试源码跨平台路径 / 固定名资源 lint

扫描 apps/、libs/ 与 strategies/ 下的测试文件，三条独立检查：

1. **禁止写死 POSIX 绝对路径**："/home/..."  "/Users/..."  "/root/..."
   这类字面量在 Linux 上能通过，在 Windows 上会被解析到当前盘符
   （例如 /home/user 变成 C:/home/user），导致 Windows CI 才发现失败。
   测试应使用 std::filesystem::temp_directory_path() / absolute() 构造路径。

2. **禁止固定名临时资源**（#136）：`temp_directory_path() / "dz_xxx"`，以及
   `channel_name = "dz_xxx"` / `.channel_name = "dz_xxx"` 这类固定 SHM 通道名
   （通道名是机器全局命名空间的一部分，并行用例会撞同一个 meta/页文件）
   `gtest_discover_tests` 把每个 TEST 注册成独立 ctest 用例，`ctest -j` 下同一
   二进制的多个用例是并发进程；固定名路径会被并发用例互相 remove_all/覆盖，
   产生与改动无关的偶发失败（实测 `DbConfigTest.StructuralViolationsThrowAndKeepFile`）。
   应改用 `libs/core/tests/test_temp_dir.h` 的 `dztrader::test::unique_temp_dir()`
   / `unique_temp_path()`（进程唯一：pid + 随机数）。

3. **禁止固定名内核对象**（#1086）：`NamedSemaphore <var>("literal")`、
   `NamedSemaphore::remove("literal")` 这类以纯字面量直接构造/删除的固定名命名信号量。
   命名信号量是跨进程共享的内核命名对象（POSIX 机器全局、`sem_unlink` 生效；Windows
   会话级命名对象、`remove` 当前为 no-op）。`gtest_discover_tests` 把每个 TEST 注册成独立
   ctest 进程，Linux `ctest -j` 并发时兄弟用例的 `TearDown` 会 `sem_unlink` 同名对象，使
   后续 `sem_open` 创建初值 0 的新对象、旧对象上的 `notify` 收不到——`wait_for` 必超时
   （#886 / #1073：`SubscriberListTest` 固定 reader 名）。名字须由本进程唯一的
   `channel_name_` 派生（如 `channel_name_ + ".sync1"`）或进程唯一后缀；字符串拼接/变量
   不报。单个例外行内豁免：命中行或紧邻上一行写
   `// NOLINT(fixed-kernel-name): <理由>`。

用法:
  python scripts/check_test_portability.py
  python scripts/check_test_portability.py --root <repo-root>

退出码: 0=通过, 1=有违规
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

DEFAULT_ROOT = Path(__file__).resolve().parents[1]
SCAN_DIRS = ("apps", "libs", "strategies")
FORBIDDEN = ('"/home/', '"/Users/', '"/root/')
EXCLUDED_PARTS = {"build", "node_modules", ".git"}

# 单个例外用**行内豁免**表达，不用整文件白名单：白名单会顺带豁免该文件后来新增的
# 真实固定名，而且唯一化实现本身其实并不产生匹配（它拼变量，不写字面量）。
# 用法：在命中行或紧邻上一行写 `// NOLINT(temp-dir-unique): <理由>`（固定路径/通道名）
# 或 `// NOLINT(fixed-kernel-name): <理由>`（固定名 NamedSemaphore，见 #1086）。
NOLINT_MARKER = "NOLINT(temp-dir-unique)"
KERNEL_NOLINT_MARKER = "NOLINT(fixed-kernel-name)"


def is_test_file(path: Path) -> bool:
    """测试目录下的 C++ 文件，或独立的 *_test.cpp / *_test.h / test_*.cpp。"""
    if any(part in EXCLUDED_PARTS for part in path.parts):
        return False
    if "tests" in path.parts:
        return True
    name = path.name
    return name.endswith(("_test.cpp", "_test.h")) or (
        name.startswith("test_") and path.suffix == ".cpp"
    )


def iter_test_files(root: Path):
    for dirname in SCAN_DIRS:
        base = root / dirname
        if not base.is_dir():
            continue
        for pattern in ("*.cpp", "*.h"):
            for path in base.rglob(pattern):
                if is_test_file(path):
                    yield path


# temp_directory_path(...) / <字面量>，且该字面量是 `/` 的完整右操作数（后面没有 `+` 拼接）
# => 固定名。三种已知变体都要覆盖（复审实测的漏洞）：
#   1. 无参调用 vs 带 `ec` 重载：temp_directory_path() / temp_directory_path(ec)
#   2. 多级路径：temp_directory_path() / "dz_x" / "sub" —— 正是本票要修的原始 bug 形状
#   3. 跨行：`temp_directory_path()` 与字面量分处两行
# 拼接（pid/随机/unique_suffix 等）是运行期唯一，不算违规。
FIXED_TEMP_RE = re.compile(
    r'temp_directory_path\s*\([^)]*\)\s*/\s*'
    r'\(?\s*"([^"]*)"\s*'
    # 字面量之后：可选的闭合括号 + 允许继续 `/ "sub"` 多级；但不得是 `+` 拼接
    r'(?:\)?\s*(?:/\s*"[^"]*"\s*)*[;,)])')


# 固定 SHM 通道名：`channel_name = "dz_x"` / `.channel_name = "test_md"`，
# 后面不跟 `+` 拼接即为固定名。通道名进内核/文件命名空间，并行用例会互踩。
FIXED_CHANNEL_RE = re.compile(
    r'channel_name_?\s*=\s*"([A-Za-z0-9_.\-]+)"\s*[,;}A-Za-z)]')


# 固定名内核对象（#1086）：`(dztrader::shm::)NamedSemaphore <var>("literal")` /
# `NamedSemaphore{"literal"}` / `NamedSemaphore::remove("literal")` / 临时对象
# `NamedSemaphore("literal")`。字面量必须是完整实参（后面紧跟 `)` / `}`，允许相邻
# 字面量拼接 `"sub_" "notify"`）；`"stg." + strategy_id` 这类运行期拼接与变量实参不在此列。
FIXED_KERNEL_RE = re.compile(
    r'(?:\b[A-Za-z_]\w*::)*\bNamedSemaphore\s*'
    r'(?:::\s*remove\s*)?'
    r'(?:[A-Za-z_]\w*\s*)?'
    r'[({]\s*"([^"]*)"(?:\s*"[^"]*")*\s*[)}]')


def strip_comments(line: str) -> str:
    """去掉行尾 // 注释与整行 /* */ 注释，避免把注释里的示例当成违规。"""
    out = []
    i = 0
    in_block = False
    while i < len(line):
        two = line[i:i + 2]
        if in_block:
            if two == '*/':
                in_block = False
                i += 2
            else:
                i += 1
            continue
        if two == '/*':
            in_block = True
            i += 2
            continue
        if two == '//':
            break
        out.append(line[i])
        i += 1
    return ''.join(out)


def check_fixed_temp_paths(root: Path, path: Path,
                           lines: list[str]) -> list[tuple[int, str, str]]:
    """固定名临时路径（#136）：命中且不在白名单则违规。

    判定依据是「字面量直接构成 temp_directory_path() / 的完整右操作数」——
    变量拼接（channel_name、unique_suffix() 等）或字面量后继续 `+` 拼接
    天然唯一，不在此列。
    """
    found: list[tuple[int, str, str]] = []
    # 跨行形态：把整个文件的非注释行按 `;` 语义拼不动，改用「当前行 + 后续 2 行」的窗口，
    # 命中时报告窗口起点行号。
    for idx, raw in enumerate(lines):
        stripped = raw.strip()
        if stripped.startswith(("*", "//")):
            continue  # 注释块里的说明文字
        line = strip_comments(raw)
        if "temp_directory_path" not in line and "channel_name" not in line:
            continue
        window = line + "".join(strip_comments(x) for x in lines[idx + 1:idx + 3])
        # 行内豁免：本行或上一行带 NOLINT 标记
        near = raw + (lines[idx - 1] if idx > 0 else "")
        if NOLINT_MARKER in near:
            continue
        match = FIXED_TEMP_RE.search(window) or FIXED_CHANNEL_RE.search(line)
        if match:
            found.append((idx + 1, match.group(1), stripped))
    return found


def check_fixed_kernel_names(path: Path,
                             lines: list[str]) -> list[tuple[int, str, str]]:
    """固定名内核对象（#1086）：字面量直接构成 NamedSemaphore 实参即违规。

    判定依据是「字面量是构造/remove 的完整实参」——`channel_name_ + ".x"`、
    变量名、`"stg." + id` 拼接都是运行期唯一，不在此列。
    """
    found: list[tuple[int, str, str]] = []
    # 与固定路径检查同理用「当前行 + 后续 2 行」窗口覆盖 clang-format 折行；
    # 命中时报告窗口起点行号。
    for idx, raw in enumerate(lines):
        stripped = raw.strip()
        if stripped.startswith(("*", "//")):
            continue  # 注释块里的说明文字
        line = strip_comments(raw)
        if "NamedSemaphore" not in line:
            continue
        window = line + " " + " ".join(strip_comments(x) for x in lines[idx + 1:idx + 3])
        # 行内豁免：本行或上一行带 NOLINT 标记
        near = raw + (lines[idx - 1] if idx > 0 else "")
        if KERNEL_NOLINT_MARKER in near:
            continue
        match = FIXED_KERNEL_RE.search(window)
        if match:
            name = "".join(re.findall(r'"([^"]*)"', match.group(0)))
            found.append((idx + 1, name, stripped))
    return found


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=DEFAULT_ROOT,
                        help="仓库根目录（默认：脚本所在仓库）")
    args = parser.parse_args()
    root = args.root.resolve()
    if not root.is_dir():
        print(f"error: root is not a directory: {root}", file=sys.stderr)
        return 2

    violations: list[tuple[Path, int, str]] = []
    fixed_temp: list[tuple[Path, int, str, str]] = []
    fixed_kernel: list[tuple[Path, int, str, str]] = []
    scanned = 0
    for path in sorted(set(iter_test_files(root))):
        scanned += 1
        try:
            lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
        except OSError as exc:
            print(f"warning: cannot read {path}: {exc}", file=sys.stderr)
            continue
        for lineno, line in enumerate(lines, 1):
            if any(token in line for token in FORBIDDEN):
                violations.append((path, lineno, line.strip()))
        for lineno, name, line in check_fixed_temp_paths(root, path, lines):
            fixed_temp.append((path, lineno, name, line))
        for lineno, name, line in check_fixed_kernel_names(path, lines):
            fixed_kernel.append((path, lineno, name, line))

    failed = False
    if violations:
        for path, lineno, line in violations:
            rel = path.relative_to(root)
            print(f"{rel}:{lineno}: hardcoded POSIX absolute path: {line}")
        print(f"FAILED: {len(violations)} hardcoded POSIX path violation(s) "
              f"in {scanned} test files")
        failed = True

    if fixed_temp:
        for path, lineno, name, line in fixed_temp:
            rel = path.relative_to(root)
            print(f"{rel}:{lineno}: fixed-name temp path \"{name}\" collides under "
                  f"ctest -j (use dztrader::test::unique_temp_dir/unique_temp_path): {line}")
        print(f"FAILED: {len(fixed_temp)} fixed-name temp path violation(s) "
              f"in {scanned} test files; see libs/core/tests/test_temp_dir.h (#136)")
        failed = True

    if fixed_kernel:
        for path, lineno, name, line in fixed_kernel:
            rel = path.relative_to(root)
            print(f"{rel}:{lineno}: fixed-name kernel object \"{name}\" collides under "
                  f"ctest -j (derive from channel_name_ / process-unique suffix): {line}")
        print(f"FAILED: {len(fixed_kernel)} fixed-name kernel object violation(s) "
              f"in {scanned} test files; see #1086 (NamedSemaphore literal name)")
        failed = True

    if failed:
        return 1

    print(f"OK: {scanned} test files scanned, no hardcoded POSIX home paths, "
          f"no fixed-name temp paths, no fixed-name kernel objects")
    return 0


def selftest() -> int:
    """检查器自测：确认已知绕过形态都被拦住，且唯一化写法不误报。

    存在的理由（#136）：这些形态曾被逐行匹配漏掉——多级路径正是本票要修的原始 bug
    形状，`temp_directory_path(ec)` 是合法重载，折行是 clang-format ColumnLimit=100
    的常规产物。没有自测的话，正则被"简化"回逐行匹配也没人会发现。
    #1086 追加固定名 `NamedSemaphore` 字面量规则的正/负例。
    """
    temp_cases = [
        # (说明, 代码, 是否应报)
        ("单行固定名", 'auto a = std::filesystem::temp_directory_path() / "dz_x";', True),
        ("ec 重载", 'auto b = std::filesystem::temp_directory_path(ec) / "dz_x";', True),
        ("多级固定路径", 'auto c = std::filesystem::temp_directory_path() / "dz_x" / "sub";', True),
        ("折行", 'auto d = std::filesystem::temp_directory_path() /\n"dz_x";', True),
        ("固定通道名", 'channel_name_ = "dz_x";', True),
        ("拼接后缀（唯一）", 'auto e = std::filesystem::temp_directory_path() / ("dz_x_" + suffix);', False),
        ("变量（唯一）", 'auto f = std::filesystem::temp_directory_path() / channel_name;', False),
        ("行内注释", 'int z = 0;  // temp_directory_path() / "dz_x";', False),
    ]
    kernel_cases = [
        # (说明, 代码, 是否应报)
        ("固定 NamedSemaphore", 'NamedSemaphore sem("sub_sync_1");', True),
        ("限定名 NamedSemaphore", 'dztrader::shm::NamedSemaphore sem("sub_sync_1");', True),
        ("花括号构造", 'NamedSemaphore sem{"sub_sync_1"};', True),
        ("remove 字面量", 'NamedSemaphore::remove("sub_sync_1");', True),
        ("临时对象", 'auto s = NamedSemaphore("sub_sync_1");', True),
        ("折行构造", 'NamedSemaphore sem(\n"sub_sync_1");', True),
        ("折行 remove", 'NamedSemaphore::remove(\n"sub_sync_1");', True),
        ("相邻字面量拼接", 'NamedSemaphore sem("sub_" "notify");', True),
        ("channel 前缀派生", 'NamedSemaphore sem(channel_name_ + ".sync1");', False),
        ("折行变量实参", 'NamedSemaphore sem(\nchannel_name_ + ".sync1");', False),
        ("变量实参", 'NamedSemaphore sem(notify_name);', False),
        ("字面量拼接", 'NamedSemaphore sem("stg." + strategy_id_);', False),
        ("行内 NOLINT",
         'NamedSemaphore sem("sub_sync_1");  // NOLINT(fixed-kernel-name): fixture', False),
        ("上一行 NOLINT",
         '// NOLINT(fixed-kernel-name): fixture\nNamedSemaphore sem("sub_sync_1");', False),
        ("注释", '// NamedSemaphore sem("sub_sync_1");', False),
    ]
    failures = 0
    for label, code, should_flag in temp_cases:
        lines = code.split("\n")
        # 单行用例补一个前导空行，避免命中"上一行 NOLINT"分支
        hits = check_fixed_temp_paths(Path("."), Path("probe_test.cpp"), [""] + lines)
        flagged = bool(hits)
        if flagged != should_flag:
            print(f"selftest FAIL: {label}: expected flagged={should_flag}, got {flagged}")
            failures += 1
    for label, code, should_flag in kernel_cases:
        lines = code.split("\n")
        hits = check_fixed_kernel_names(Path("probe_test.cpp"), [""] + lines)
        flagged = bool(hits)
        if flagged != should_flag:
            print(f"selftest FAIL: {label}: expected flagged={should_flag}, got {flagged}")
            failures += 1
    if failures:
        return 1
    print(f"selftest OK: {len(temp_cases)} temp-path cases + "
          f"{len(kernel_cases)} kernel-object cases")
    return 0


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    sys.exit(main())
