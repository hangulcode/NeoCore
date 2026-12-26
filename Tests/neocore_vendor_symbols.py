import pathlib
import subprocess
import sys


def symbols(tool, archive):
    # MSVC의 정적 라이브러리 인덱스와 nm의 외부 심볼 목록에서 마지막 열만 읽는다.
    if pathlib.Path(tool).stem.lower() == "link":
        args = [tool, "/dump", "/nologo", "/linkermember:1", archive]
    else:
        args = [tool, "-g", archive]
    output = subprocess.check_output(args).decode("utf-8", errors="replace")
    for line in output.splitlines():
        fields = line.split()
        if fields:
            # Mach-O와 x86 COFF는 C 심볼 앞에 밑줄을 하나 더 붙인다.
            yield fields[-1].lstrip("_")


def main():
    tool, *archives = sys.argv[1:]
    names = {name for archive in archives for name in symbols(tool, archive)}
    leaks = sorted(name for name in names if name.startswith(("yyjson_", "unsafe_yyjson_", "pcre2_")))
    if leaks:
        raise SystemExit("Unprefixed vendor symbols:\n" + "\n".join(leaks))
    for required in ("neocore_yyjson_read_number", "neocore_yyjson_private_str_pool_grow",
                     "neocore_pcre2_compile_8", "neocore_pcre2_private_default_tables_8"):
        if required not in names:
            raise SystemExit("Missing bundled symbol: " + required)


if __name__ == "__main__":
    main()
