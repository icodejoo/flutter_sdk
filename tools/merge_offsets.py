"""把重新提取的 runtime_offsets 段合并回 runtime_offsets_extracted.h。

只替换生成文件里出现的配置段（按 #if 条件 + JIT/AOT 区分），其余段原样保留。
用法：merge_offsets.py <原头文件> <只含部分配置的新头文件> <输出>
退出码 0；打印每段是否变化，供 CI 日志核对。
"""
import re
import sys

# 条件可能被 clang-format 拆成多行（行尾反斜杠续行），要整段取进来。
_SECTION = re.compile(r"^#if ((?:[^\n]*\\\n)*[^\n]*)\n(.*?)^#endif[^\n]*\n(?:\s*//[^\n]*\n)*", re.S | re.M)


def _cond(cond: str) -> str:
    """去掉续行与空白后的条件。"""
    return re.sub(r"[\s\\]+", " ", cond).strip()


def _values(body: str) -> dict[str, str]:
    """段内的 名字 -> 值，与排版（clang-format 换行、空白）无关。"""
    flat = re.sub(r"\s+", " ", body)
    out = {}
    for stmt in flat.split(";"):
        if "=" in stmt:
            lhs, rhs = stmt.split("=", 1)
            out[lhs.split()[-1]] = re.sub(r"\s+", "", rhs)
    return out


def sections(text: str) -> dict:
    """解析出 {key: (起止位置, 条件原文, 正文)}。"""
    # 生成脚本先写全部 JIT 段、再写全部 AOT 段，同一条件第二次出现即 AOT 段
    # （IA32 的 AOT 段是空的，不能靠正文里有没有 AOT_ 前缀来认）。
    out = {}
    for m in _SECTION.finditer(text):
        cond = _cond(m.group(1))
        key = (cond, (cond, False) in out)
        if key in out:
            raise ValueError(f"section appears more than twice: {cond}")
        if key[1] != ("AOT_" in m.group(2)) and m.group(2).strip():
            raise ValueError(f"JIT/AOT order does not match body: {cond}")
        out[key] = (m.span(), m.group(1), m.group(2))
    return out


def main() -> int:
    orig_path, gen_path, out_path = sys.argv[1:4]
    orig = open(orig_path, encoding="utf-8").read()
    gen = sections(open(gen_path, encoding="utf-8").read())
    old = sections(orig)
    missing = [k for k in gen if k not in old]
    if missing:
        print("generated sections not found in original:", missing)
        return 1
    # 从后往前替换，位置不失效。
    for key, (span, _, _) in sorted(old.items(), key=lambda kv: -kv[1][0][0]):
        if key not in gen:
            continue
        g_body = gen[key][2]
        changed = _values(old[key][2]) != _values(g_body)
        print(f"{'CHANGED' if changed else 'same   '} {'AOT' if key[1] else 'JIT'} {key[0]}")
        start, end = span
        cond = old[key][1]
        tail = orig[start:end]
        tail = tail[tail.index("#endif"):]
        orig = orig[:start] + f"#if {cond}\n{g_body}" + tail + orig[end:]
    open(out_path, "w", encoding="utf-8", newline="\n").write(orig)
    return 0


if __name__ == "__main__":
    sys.exit(main())
