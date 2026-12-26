"""Windows에서 시작 파일과 중첩 모듈이 선택한 드라이브를 유지하는지 확인한다."""

import ctypes
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from debug_adapter_regression import Session, initialize
from lsp_editor_regression import at, open_source, request


def check_debugger(exe, root, entry, library, options, launch):
    dap = Session(exe, "--dap", root, options)
    try:
        initialize(dap)
        reply = dap.response(dap.request("launch", {"program": str(entry), **launch}))
        assert reply["success"], reply
        dap.wait(lambda msg: msg.get("event") == "initialized")
        locations = [(entry, 2), (library / "util.nc", 3), (library / "deep.nc", 2)]
        for path, line in locations:
            reply = dap.response(dap.request("setBreakpoints", {
                "source": {"path": str(path)}, "breakpoints": [{"line": line}]}))
            assert reply["body"]["breakpoints"][0]["verified"], (path, reply)
        dap.response(dap.request("configurationDone"))
        for path, line in locations:
            dap.stop("breakpoint")
            frame = dap.response(dap.request("stackTrace"))["body"]["stackFrames"][0]
            assert Path(frame["source"]["path"]) == path and frame["line"] == line, frame
            dap.response(dap.request("continue", {"threadId": 1}))
        dap.wait(lambda msg: msg.get("event") == "terminated")
        dap.exit_cleanly()
    finally:
        dap.close()


def check_editor(exe, root, entry, library, options):
    client = Session(exe, "--lsp", root, options)
    uri = entry.as_uri()
    source = entry.read_text(encoding="utf-8")
    target = (library / "util.nc").as_uri()

    def diagnostics(path):
        return client.wait(lambda msg: msg.get("method") == "textDocument/publishDiagnostics"
                           and msg["params"]["uri"].lower() == path.lower())["params"]["diagnostics"]

    try:
        request(client, "initialize", {})
        open_source(client, uri, source)
        assert not diagnostics(uri)
        location = at(client, uri, "definition", source, "util.Get", "Get")
        assert location and location["uri"].lower() == target.lower(), location
        # 중간 파일을 열지 않아도 두 번째 모듈의 미저장 변경이 반영되어야 한다.
        open_source(client, (library / "deep.nc").as_uri(), "public int Value(int n){return n;}")
        errors = diagnostics(target)
        assert len(errors) == 1 and "function argument count" in errors[0]["message"], errors
        request(client, "shutdown", {})
        client.raw({"jsonrpc": "2.0", "method": "exit"})
        client.exit_cleanly()
    finally:
        client.close()


def check_paths(exe, root, library):
    (library / "util.nc").write_text("import deep;\npublic int Get(){\n return deep.Value();\n}", encoding="utf-8")
    (library / "deep.nc").write_text("public int Value(){\n return 7;\n}", encoding="utf-8")
    # 같은 폴더를 쓰는 기본 설정과 라이브러리만 다른 드라이브에 둔 설정을 모두 검사한다.
    for fixed in (False, True):
        entry = (root if fixed else library) / "main.nc"
        entry.write_text("import util;\nprint(util.Get());", encoding="utf-8")
        options = ["--preserve-path-case"] if fixed else []
        check_debugger(exe, root, entry, library, options, {"libPath": library.as_posix()} if fixed else {})
        if fixed:
            options += ["--lib-path", library.as_posix()]
        check_editor(exe, root, entry, library, options)
        for path in (entry, library / "deep.nc"):
            original = path.read_text(encoding="utf-8")
            invalid = "int n = missing;" if path == entry else "public int Value(){return missing;}"
            path.write_text(invalid, encoding="utf-8")
            result = subprocess.run([exe, *options, "--check", entry], capture_output=True, encoding="utf-8", timeout=15)
            assert result.returncode == 1 and path.as_posix().lower() + ":1:" in result.stderr.lower(), result
            path.write_text(original, encoding="utf-8")


def main(exe):
    with tempfile.TemporaryDirectory(prefix="neocore-subst-") as directory:
        root = Path(directory)
        project = root / "Project"
        project.mkdir()
        # 기존 드라이브를 건드리지 않고 이 검사에서 만든 연결만 해제한다.
        used = ctypes.windll.kernel32.GetLogicalDrives()
        drive = next((chr(65 + i) + ":" for i in reversed(range(3, 26)) if not used & (1 << i)), None)
        if not drive:
            print("No unused drive letter for subst")
            return 77
        subst = Path(os.environ["SystemRoot"]) / "System32" / "subst.exe"
        library = Path(drive + "/")
        subprocess.run([subst, drive, project.resolve()], check=True)
        try:
            check_paths(exe, root, library)
        finally:
            if library.samefile(project):
                subprocess.run([subst, drive, "/d"], check=True)
    return 0


if __name__ == "__main__":
    sys.exit(main(Path(sys.argv[1]).resolve()))
