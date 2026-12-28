"""Check platform probes, Windows SDK includes, and Win32 API spelling."""

import re
import sys
from bisect import bisect_right
from pathlib import Path
from posixpath import normpath


SOURCE_DIRECTORIES = ("modules", "examples", "benchmarks", "tools")
SOURCE_EXTENSIONS = {".h", ".hpp", ".cpp", ".m", ".mm"}
PLATFORM_HEADER = "modules/core/include/radray/platform.h"
WIN32_INCLUDE = "radray/win32_headers.h"
WIN32_HEADER = f"modules/core/include/{WIN32_INCLUDE}"
LEGACY_INCLUDE = "platform/win32_headers.h"
D3D12_BACKEND = "radray/gpu_impl/backend"
WIN32_WRAPPERS = {
    WIN32_INCLUDE,
    f"{D3D12_BACKEND}/d3d12_helper.h",
    f"{D3D12_BACKEND}/d3d12_impl.h",
    f"{D3D12_BACKEND}/swap_chain_d3d12.h",
}

SPLICE = re.compile(r"\\\n")
NON_CODE = re.compile(
    r"""(?P<comment>//[^\n]*|/\*[\s\S]*?\*/)"""
    r"""|(?P<number>(?<!\w)(?:[0-9]|\.[0-9])(?:[eEpP][+-]|[\w.]|'\w)*)"""
    r'|(?<!\w)(?:u8|u|U|L)?R"(?P<delimiter>[^\s()\\]{0,16})\([\s\S]*?\)(?P=delimiter)"'
    r"""|"(?:\\[^\n]|[^"\\\n])*"|'(?:\\[^\n]|[^'\\\n])*'"""
)
DIRECTIVE = re.compile(
    r"^[^\S\n]*#[^\S\n]*(?P<name>include|if|ifdef|ifndef|elif)\b(?P<body>[^\n]*)",
    re.MULTILINE,
)
HEADER_NAME = re.compile(r'<([^>\n]+)>|"([^"\n]+)"')
NATIVE_MACRO = re.compile(
    r"\b(?:_WIN32|_WIN64|__linux__|__APPLE__|__FreeBSD__|__NetBSD__|__OpenBSD__"
    r"|_MSC_VER|__clang__|__GNUC__)\b"
)
SDK_HEADER = re.compile(
    r"(?:directx/.+|(?:dxgi|d3d|wrl).*|objbase\.h|objidl\.h|unknwn\.h|imm\.h"
    r"|rpc(?:ndr)?\.h|vulkan/vulkan_win32\.h)"
)
UNSUFFIXED_API = re.compile(
    r"(?:(?P<member>\.|->)\s*)?\b(?P<api>"
    r"CreateEvent|CreateFile|CreateWindow(?:Ex)?|DefWindowProc|DeleteFile|DispatchMessage"
    r"|FormatMessage|GetEnvironmentVariable|GetMessage|GetModuleFileName|GetModuleHandle(?:Ex)?"
    r"|GetMonitorInfo|GetProp|GetWindowLong(?:Ptr)?|LoadCursor|LoadLibrary(?:Ex)?|OutputDebugString"
    r"|PeekMessage|PostMessage|RegisterClass(?:Ex)?|RemoveProp|SendMessage|SetEnvironmentVariable"
    r"|SetProp|SetWindowLong(?:Ptr)?|UnregisterClass)\s*\("
)


def mask_non_code(match: re.Match[str]) -> str:
    if match["number"] is not None:
        return match[0]
    # Comments are whitespace. Literals still occupy a token position.
    fill = " " if match["comment"] is not None else "@"
    return fill * len(match[0])


def lint_file(root: Path, path: Path) -> list[tuple[int, str]]:
    source = path.read_text(encoding="utf-8-sig")
    # Splice before lexing so continued directives, comments, and tokens are handled alike.
    splice_offsets = [match.start() - 2 * index for index, match in enumerate(SPLICE.finditer(source))]
    source = SPLICE.sub("", source)
    code = NON_CODE.sub(mask_non_code, source)
    relative = path.relative_to(root)
    is_win32_header = relative.as_posix() == WIN32_HEADER
    public_header = relative.parts[0] == "modules" and relative.parts[2:3] == ("include",)
    may_include_win32 = is_win32_header or relative.match(
        f"modules/gpu_impl/include/{D3D12_BACKEND}/*d3d12*.h"
    )
    saw_win32_wrapper = False
    findings = []

    for directive in DIRECTIVE.finditer(code):
        body = directive["body"]
        if directive["name"] != "include":
            if relative.as_posix() != PLATFORM_HEADER:
                for macro in NATIVE_MACRO.finditer(body):
                    findings.append((directive.start("body") + macro.start(), f"use radray/platform.h instead of {macro[0]}"))
            continue

        start = directive.end() - len(body.lstrip())
        header = HEADER_NAME.match(source, start, directive.end())
        if not header:
            continue
        spelling = header[1] or header[2]
        name = normpath(spelling.replace("\\", "/")).lower()
        if name == LEGACY_INCLUDE or name.endswith(f"/{LEGACY_INCLUDE}"):
            findings.append((start, f"use <{WIN32_INCLUDE}> instead of <{spelling}>"))
        if name == "windows.h":
            if is_win32_header:
                saw_win32_wrapper = True
            else:
                findings.append((start, f"include <{WIN32_INCLUDE}> instead of <{spelling}>"))

        quoted_wrapper = header[2] is not None and name.rsplit("/", 1)[-1] in {"win32_headers.h", "win32_window.h"}
        is_wrapper = name in WIN32_WRAPPERS or quoted_wrapper
        # Project-local quoted headers such as d3d12_diagnostics.h also match SDK prefixes.
        is_sdk = SDK_HEADER.fullmatch(name) is not None and (header[2] is None or not (path.parent / spelling).is_file())
        if is_sdk and not saw_win32_wrapper:
            findings.append((start, f"include <{WIN32_INCLUDE}> before <{spelling}>"))
        if public_header and not may_include_win32 and (is_wrapper or is_sdk):
            findings.append((start, f"keep <{spelling}> out of this public header"))
        saw_win32_wrapper |= is_wrapper

    for call in UNSUFFIXED_API.finditer(code):
        if call["member"] is None:
            api = call["api"]
            findings.append((call.start("api"), f"use {api}W instead of {api}"))

    return [
        (source.count("\n", 0, offset) + bisect_right(splice_offsets, offset) + 1, message)
        for offset, message in sorted(findings)
    ]


def main() -> int:
    root = Path(__file__).resolve().parent.parent
    failed = False
    for directory in SOURCE_DIRECTORIES:
        for path in sorted((root / directory).rglob("*")):
            if path.suffix.lower() not in SOURCE_EXTENSIONS or not path.is_file():
                continue
            for line, message in lint_file(root, path):
                print(f"{path.relative_to(root).as_posix()}:{line}: {message}", file=sys.stderr)
                failed = True
    if failed:
        return 1
    print("Platform header hygiene checks passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
