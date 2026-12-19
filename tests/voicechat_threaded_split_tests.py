"""Compile and run the production ThreadedVoiceFX pipeline under deterministic adapters."""
from pathlib import Path
import argparse
import subprocess
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument("--compiler", default="c++")
parser.add_argument("--msvc", action="store_true")
parser.add_argument("--sanitize", action="store_true")
parser.add_argument("--tsan", action="store_true")
parser.add_argument("--source", type=Path)
args = parser.parse_args()

root = Path(__file__).resolve().parents[1]
source = (args.source or root / "source/modules/voicechat.cpp").read_text(encoding="utf-8")


def extract_namespace(name: str) -> str:
    marker = f"namespace {name}\n{{"
    start = source.index(marker)
    opening = source.index("{", start)
    depth = 0
    in_string = False
    in_char = False
    in_line_comment = False
    in_block_comment = False
    i = opening
    n = len(source)
    while i < n:
        ch = source[i]
        nxt = source[i + 1] if i + 1 < n else ""
        if in_line_comment:
            if ch == "\n":
                in_line_comment = False
        elif in_block_comment:
            if ch == "*" and nxt == "/":
                in_block_comment = False
                i += 1
        elif in_string:
            if ch == "\\":
                i += 1
            elif ch == '"':
                in_string = False
        elif in_char:
            if ch == "\\":
                i += 1
            elif ch == "'":
                in_char = False
        else:
            if ch == "/" and nxt == "/":
                in_line_comment = True
                i += 1
            elif ch == "/" and nxt == "*":
                in_block_comment = True
                i += 1
            elif ch == '"':
                in_string = True
            elif ch == "'":
                in_char = True
            elif ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    return source[start : i + 1]
        i += 1
    raise AssertionError("Unterminated namespace: " + name)


threaded_ns = extract_namespace("ThreadedVoiceFX")
template = (root / "tests/voicechat_threaded_split_harness.cpp").read_text(encoding="utf-8")
assert template.count("// INSERT_PRODUCTION_THREADED_VOICEFX") == 1

with tempfile.TemporaryDirectory(prefix="voicechat-threaded-split-") as directory:
    directory = Path(directory)
    cpp = directory / "voicechat_threaded_split.cpp"
    cpp.write_text(
        template.replace("// INSERT_PRODUCTION_THREADED_VOICEFX", threaded_ns),
        encoding="utf-8",
    )
    binary = directory / ("voicechat_threaded_split.exe" if args.msvc else "voicechat_threaded_split")
    if args.msvc:
        command = [args.compiler, "/nologo", "/EHsc", "/std:c++17", "/W4", str(cpp), "/Fe:" + str(binary)]
    else:
        command = [args.compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-pedantic", "-pthread"]
        if args.tsan:
            command.append("-fsanitize=thread")
        elif args.sanitize:
            command.append("-fsanitize=address,undefined")
        command.extend([str(cpp), "-o", str(binary)])
    subprocess.run(command, cwd=directory, check=True)
    subprocess.run([str(binary)], cwd=directory, check=True, timeout=30)
