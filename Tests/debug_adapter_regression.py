"""콘솔 DAP/LSP의 프로토콜과 실행 수명 회귀 검사."""

import argparse
import json
import os
from pathlib import Path
import queue
import subprocess
import tempfile
import threading
import time


class Session:
    def __init__(self, exe, mode, cwd, extra=()):
        self.process = subprocess.Popen(
            [str(exe), mode, *extra], cwd=cwd, stdin=subprocess.PIPE,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.messages = queue.Queue()
        self.history = []
        self.seq = 1
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()

    def read(self):
        try:
            while True:
                header = self.process.stdout.readline()
                if not header:
                    self.messages.put(None)
                    return
                assert header.startswith(b"Content-Length:"), header
                size = int(header.split(b":", 1)[1])
                assert 0 < size <= 1024 * 1024, "oversized adapter response"
                assert self.process.stdout.readline() == b"\r\n"
                data = self.process.stdout.read(size)
                assert len(data) == size
                self.messages.put(json.loads(data.decode("utf-8")))
        except BaseException as error:
            self.messages.put(error)

    @staticmethod
    def frame(data, header_name="Content-Length"):
        if isinstance(data, dict):
            data = json.dumps(data, ensure_ascii=True).encode()
        elif isinstance(data, str):
            data = data.encode()
        return f"{header_name}: {len(data)}\r\n\r\n".encode() + data

    def raw(self, data, header_name="Content-Length", flush=True):
        self.process.stdin.write(self.frame(data, header_name))
        if flush:
            self.process.stdin.flush()

    def request(self, command, arguments=None, header_name="Content-Length", flush=True):
        seq = self.seq
        self.seq += 1
        # arguments를 먼저 직렬화해 "seq" 문자열이 최상위 seq를 가리지 못하는지 검사한다.
        self.raw({"arguments": arguments or {}, "seq": seq, "type": "request", "command": command}, header_name, flush)
        return seq

    def wait(self, predicate, timeout=5):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            message = self.messages.get(timeout=max(0.01, end - time.monotonic()))
            assert message is not None, "adapter exited before response"
            if isinstance(message, BaseException):
                raise message
            self.history.append(message)
            if predicate(message):
                return message
        raise AssertionError("adapter response timeout")

    def response(self, seq):
        return self.wait(lambda m: m.get("type") == "response" and m.get("request_seq") == seq)

    def stop(self, reason=None):
        message = self.wait(lambda m: m.get("event") == "stopped")
        if reason:
            assert message["body"]["reason"] == reason, message
        return message

    def close(self):
        if self.process.poll() is None:
            self.process.kill()
        self.process.communicate(timeout=5)

    def exit_cleanly(self):
        assert self.process.wait(timeout=5) == 0


def initialize(session):
    assert session.response(session.request("initialize", {"supportsVariableType": True}))["success"]


def launch(session, script, library, breakpoints=None):
    result = session.response(session.request("launch", {"program": str(script), "libPath": str(library)}))
    assert result["success"], result
    session.wait(lambda m: m.get("event") == "initialized")
    if breakpoints is not None:
        result = session.response(session.request("setBreakpoints", {
            "source": {"path": str(script)}, "breakpoints": breakpoints}))
    return result


def check_sort_fault(dap, script, library, element_type, declaration, values):
    script.write_text(
        f"bool Compare({element_type} a, {element_type} b) {{\n"
        ' string context="comparing";\n'
        ' print("cmp|" .. a .. "|" .. b);\n'
        ' map<string,int> lookup={};\n'
        ' return lookup["absent"]>0;\n'
        '}\n'
        'void Caller(int seed) {\n'
        ' int marker=seed+5;\n'
        f' {declaration}\n'
        ' items.sort(Compare);\n'
        '}\n'
        'Caller(37);\n', encoding="utf-8")
    initialize(dap)
    launch(dap, script, library)
    dap.response(dap.request("configurationDone"))
    dap.stop("exception")

    # 정렬 구현마다 첫 비교 순서가 다를 수 있으므로 오류 직전 스크립트가 출력한 순서와 비교한다.
    output = "".join(m["body"]["output"] for m in dap.history if m.get("event") == "output")
    pairs = [line.split("|")[1:] for line in output.splitlines() if line.startswith("cmp|")]
    assert len(pairs) == 1 and sorted(pairs[0]) == sorted(values), output

    frames = dap.response(dap.request("stackTrace"))["body"]["stackFrames"]
    expected = [("Compare", 5), ("Caller", 10), ("##_global", 12)]
    assert [(f["name"], f["line"]) for f in frames] == expected, frames
    assert all(Path(f["source"]["path"]).resolve() == script.resolve() for f in frames), frames
    description = dap.response(dap.request("exceptionInfo"))["body"]["description"]
    assert "map key not found: absent" in description, description
    error_frames = [s.strip().split(" [IP(")[0] for s in description.splitlines() if " [IP(" in s]
    assert error_frames == [f'{f["name"]} at {f["source"]["path"]}:{f["line"]}' for f in frames], description

    def locals_at(frame):
        scopes = dap.response(dap.request("scopes", {"frameId": frame["id"]}))["body"]["scopes"]
        ref = next(s["variablesReference"] for s in scopes if s["name"] == "Locals")
        variables = dap.response(dap.request("variables", {"variablesReference": ref}))["body"]["variables"]
        return {v["name"]: v["value"] for v in variables}

    comparator = locals_at(frames[0])
    expected_args = [json.dumps(x) for x in pairs[0]] if element_type == "string" else pairs[0]
    assert [comparator["a"], comparator["b"]] == expected_args, comparator
    assert comparator["context"] == '"comparing"' and comparator["lookup"] == "map(0)", comparator
    caller = locals_at(frames[1])
    assert caller["seed"] == "37" and caller["marker"] == "42", caller
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_local_block_scopes(dap, script, library):
    script.write_text(
        'void BlockScopes() {\n'
        ' int n=10;\n'
        ' int seen=0;\n'
        ' {\n'
        '  int n=20;\n'
        '  int leftOnly=21;\n'
        '  seen=n;\n'
        ' }\n'
        ' {\n'
        '  int rightOnly=30;\n'
        '  seen+=n;\n'
        ' }\n'
        ' seen+=n;\n'
        ' print(seen);\n'
        '}\n'
        'BlockScopes();\n', encoding="utf-8")
    stops = [(7, {"n": "20", "seen": "0", "leftOnly": "21"}),
             (11, {"n": "10", "seen": "20", "rightOnly": "30"}),
             (13, {"n": "10", "seen": "30"}),
             # 함수의 닫는 중괄호에서 암묵적 반환을 실행하기 전에는 본문 변수만 남는다.
             (15, {"n": "10", "seen": "40"})]
    initialize(dap)
    reply = launch(dap, script, library, [{"line": line} for line, _ in stops])
    assert all(point["verified"] for point in reply["body"]["breakpoints"]), reply
    dap.response(dap.request("configurationDone"))
    for line, expected in stops:
        dap.stop("breakpoint")
        frame = dap.response(dap.request("stackTrace"))["body"]["stackFrames"][0]
        assert (frame["name"], frame["line"]) == ("BlockScopes", line), frame
        scopes = dap.response(dap.request("scopes", {"frameId": frame["id"]}))["body"]["scopes"]
        ref = next(scope["variablesReference"] for scope in scopes if scope["name"] == "Locals")
        variables = dap.response(dap.request("variables", {"variablesReference": ref}))["body"]["variables"]
        # 같은 이름은 한 번만 보여야 한다. 딕셔너리로 바꾸면 중복된 n을 놓친다.
        assert sorted((v["name"], v["value"]) for v in variables) == sorted(expected.items()), (line, variables)
        for name in ("n", "seen", "leftOnly", "rightOnly"):
            watch = dap.response(dap.request("evaluate", {"expression": name, "frameId": frame["id"], "context": "watch"}))
            assert watch["success"] and watch["body"]["result"] == expected.get(name, "not available"), (line, name, watch)
        assert dap.response(dap.request("continue"))["success"]
    dap.wait(lambda m: m.get("event") == "terminated")
    assert any(m.get("event") == "output" and m["body"]["output"].strip() == "40" for m in dap.history)
    dap.exit_cleanly()


def check_variable_type_capability(start, root, library):
    script = root / "variable-types.nc"
    script.write_text("void Inspect(bool enabled){\nprint(enabled);\n}\nInspect(true);\n", encoding="utf-8")
    for enabled in (True, False, None):
        dap = start()
        arguments = {} if enabled is None else {"supportsVariableType": enabled}
        assert dap.response(dap.request("initialize", arguments))["success"]
        launch(dap, script, library, [{"line": 2}])
        dap.response(dap.request("configurationDone"))
        dap.stop("breakpoint")
        watch = dap.response(dap.request("evaluate", {"expression": "enabled"}))["body"]
        ref = dap.response(dap.request("scopes", {"frameId": 0}))["body"]["scopes"][0]["variablesReference"]
        entries = dap.response(dap.request("variables", {"variablesReference": ref}))["body"]["variables"]
        variable = next(v for v in entries if v["name"] == "enabled")
        assert (watch["result"], variable["value"]) == ("true", "true"), (watch, variable)
        for entry in (watch, variable):
            assert (entry.get("type") == "bool") if enabled else ("type" not in entry), entry
        dap.response(dap.request("disconnect"))
        dap.exit_cleanly()


def check_legacy_breakpoints(dap, root, library):
    entry, child = root / "legacy.nc", library / "legacy_child.nc"
    entry.write_text("import legacy_child;\nint n=0;\nn=1;\nn=2;\nprint(legacy_child.Read());\n", encoding="utf-8")
    child.write_text("public int Read(){\nreturn 7;\n}\n", encoding="utf-8")
    initialize(dap)
    launch(dap, entry, library)

    def set_points(path, **options):
        arg = {"source": {"path": str(path)}, **options}
        return dap.response(dap.request("setBreakpoints", arg))["body"]["breakpoints"]

    assert len(set_points(entry, breakpoints=[{"line": 2}, {"line": 3}])) == 2
    # 두 형식이 함께 오면 최신 배열이 지정한 줄에서 멈춰야 한다.
    assert set_points(child, breakpoints=[{"line": 2}], lines=[3]) == [{"verified": True, "line": 2}]
    assert set_points(entry, breakpoints=[], lines=[2]) == []
    assert set_points(entry, lines=[4]) == [{"verified": True, "line": 4}]
    dap.response(dap.request("configurationDone"))
    for path, line in ((entry, 4), (child, 2)):
        dap.stop("breakpoint")
        frame = dap.response(dap.request("stackTrace"))["body"]["stackFrames"][0]
        assert Path(frame["source"]["path"]).samefile(path) and frame["line"] == line, frame
        dap.response(dap.request("continue"))
    dap.wait(lambda m: m.get("event") == "terminated")
    dap.exit_cleanly()


def check_add_running_breakpoint(dap, root, library):
    entry = root / "running-add.nc"
    entry.write_text("int n=0;\nwhile(true){\n n+=1;\n}\n", encoding="utf-8")
    initialize(dap)
    launch(dap, entry, library)
    assert dap.response(dap.request("configurationDone"))["success"]
    # sleep 없이 명령 예산만으로 실행을 나눈다. 정지 전에는 스택 조회를 계속 거절한다.
    assert not dap.response(dap.request("stackTrace"))["success"]
    reply = dap.response(dap.request("setBreakpoints", {
        "source": {"path": str(entry)}, "breakpoints": [{"line": 3}, {"line": 50}]}))
    assert reply["success"], reply
    valid, invalid = reply["body"]["breakpoints"]
    assert valid == {"verified": True, "line": 3} and not invalid["verified"], reply
    dap.stop("breakpoint")
    frame = dap.response(dap.request("stackTrace"))["body"]["stackFrames"][0]
    assert Path(frame["source"]["path"]).samefile(entry) and frame["line"] == 3, frame
    assert dap.response(dap.request("disconnect"))["success"]
    dap.exit_cleanly()


def check_clear_running_breakpoints(dap, root, library):
    entry, child = root / "running-clear.nc", library / "running_child.nc"
    entry.write_text("import running_child;\nfor(int i in 0,2){\n running_child.Tick();\n"
                     " sleep(0); sleep(0); sleep(0);\n}\nrunning_child.Done();\n", encoding="utf-8")
    child.write_text("public void Tick(){print(1);}\npublic void Done(){\n print(2);\n}\n", encoding="utf-8")
    initialize(dap)
    launch(dap, entry, library, [{"line": 3}])
    points = dap.response(dap.request("setBreakpoints", {
        "source": {"path": str(child)}, "breakpoints": [{"line": 3}]}))
    assert points["body"]["breakpoints"][0]["verified"], points
    assert dap.response(dap.request("configurationDone"))["success"]
    dap.stop("breakpoint")
    frame = dap.response(dap.request("stackTrace"))["body"]["stackFrames"][0]
    assert Path(frame["source"]["path"]).samefile(entry) and frame["line"] == 3, frame

    # 두 요청을 한 번에 전송하고 sleep(0)으로 실행 구간을 나눠 호스트 타이머에 의존하지 않는다.
    resume = dap.request("continue", flush=False)
    clear = dap.request("setBreakpoints", {"source": {"path": str(entry)}, "breakpoints": []})
    assert dap.response(resume)["success"]
    reply = dap.response(clear)
    assert reply["success"] and reply["body"]["breakpoints"] == [], reply
    # 두 번째 반복의 중단점은 사라지고 다른 파일의 중단점만 남는다.
    dap.stop("breakpoint")
    frame = dap.response(dap.request("stackTrace"))["body"]["stackFrames"][0]
    assert Path(frame["source"]["path"]).samefile(child) and frame["line"] == 3, frame
    assert dap.response(dap.request("continue"))["success"]
    dap.wait(lambda m: m.get("event") == "terminated")
    dap.exit_cleanly()


def check_lsp_lifecycle(start):
    lsp = start("--lsp")

    def request(method, id):
        lsp.raw({"jsonrpc": "2.0", "id": id, "method": method, "params": {}})
        return lsp.wait(lambda m: m.get("id") == id)

    assert request("textDocument/hover", 1)["error"]["code"] == -32002
    assert "capabilities" in request("initialize", 2)["result"]
    assert request("initialize", 3)["error"]["code"] == -32600
    assert "result" in request("textDocument/hover", 4)
    assert request("shutdown", 5)["result"] is None
    assert request("textDocument/hover", 6)["error"]["code"] == -32600
    lsp.raw({"jsonrpc": "2.0", "method": "exit"})
    lsp.exit_cleanly()

    early = start("--lsp")
    early.raw({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
    early.wait(lambda m: m.get("id") == 1)
    early.raw({"jsonrpc": "2.0", "method": "exit"})
    assert early.process.wait(timeout=5) == 1


def check_windows_script_suffixes(start, root, library):
    import os
    if os.name != "nt":
        return
    source = root / "MixedSuffix.NC"
    source.write_text("print(49);\n", encoding="utf-8")
    for ext in (".NC", ".Nc", ".nC"):
        alias = source.with_suffix(ext)
        if not alias.exists():
            continue
        dap = start()
        initialize(dap)
        launch(dap, alias, library)
        dap.response(dap.request("configurationDone"))
        dap.wait(lambda m: m.get("event") == "terminated")
        assert any(m.get("event") == "output" and m["body"]["output"].strip() == "49" for m in dap.history)
        dap.exit_cleanly()
        lsp = start("--lsp")
        lsp.raw({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
        lsp.wait(lambda m: m.get("id") == 1)
        lsp.raw({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {"textDocument": {
            "uri": alias.as_uri(), "text": "int n=Missing;", "version": 1}}})
        msg = lsp.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == alias.as_uri())
        assert "Missing" in msg["params"]["diagnostics"][0]["message"], msg
        lsp.raw({"jsonrpc": "2.0", "id": 2, "method": "shutdown"})
        lsp.wait(lambda m: m.get("id") == 2)
        lsp.raw({"jsonrpc": "2.0", "method": "exit"})
        lsp.exit_cleanly()


def check_dap_file_uris(dap, root, library):
    from urllib.parse import urlsplit
    from urllib.request import url2pathname
    script = root / "공백 name #1.nc"
    script.write_text("int n=42;\nprint(n);\n", encoding="utf-8")
    uri = script.as_uri()
    assert dap.response(dap.request("initialize", {"pathFormat": "uri"}))["success"]
    launch(dap, uri, library.as_uri())
    reply = dap.response(dap.request("setBreakpoints", {"source": {"path": uri}, "breakpoints": [{"line": 2}]}))
    assert reply["body"]["breakpoints"][0]["verified"], reply
    dap.response(dap.request("configurationDone"))
    dap.stop("breakpoint")
    frame = dap.response(dap.request("stackTrace"))["body"]["stackFrames"][0]
    returned = urlsplit(frame["source"]["path"])
    assert returned.scheme == "file" and not returned.fragment and "%20" in returned.path, frame
    assert Path(url2pathname(returned.path)).samefile(script) and frame["line"] == 2, frame
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_aliased_breakpoints(dap, root):
    actual = root / "source"
    actual.mkdir()
    (actual / "main.nc").write_text('import helper;\nprint(helper.Read());\n', encoding="utf-8")
    (actual / "helper.nc").write_text('public int Read(){\n return 17;\n}\n', encoding="utf-8")
    # Windows에서는 링크 생성 권한 없이도 절대 경로 정규화를 확인한다.
    if os.name == "nt":
        (actual / "sub").mkdir()
        alias = actual / "sub" / ".."
    else:
        alias = root / "linked"
        alias.symlink_to(actual, target_is_directory=True)
    initialize(dap)
    launch(dap, alias / "main.nc", alias)
    paths = [alias / "main.nc", alias / "helper.nc"]
    for path in paths:
        result = dap.response(dap.request("setBreakpoints", {
            "source": {"path": str(path)}, "breakpoints": [{"line": 2}]}))
        assert result["body"]["breakpoints"][0]["verified"], result
    dap.response(dap.request("configurationDone"))
    for i, path in enumerate(paths):
        if i:
            dap.response(dap.request("continue", {"threadId": 1}))
        dap.stop("breakpoint")
        frame = dap.response(dap.request("stackTrace"))["body"]["stackFrames"][0]
        assert frame["line"] == 2 and Path(frame["source"]["path"]) == path, frame
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_local_file_uris(start, root):
    folder = root / "uri dir"
    folder.mkdir()
    (folder / "sibling.nc").write_text("public int Get(){return 1;}\n", encoding="utf-8")
    entry = folder / "entry.nc"
    path = entry.as_uri()[len("file://"):]
    for prefix in ("file:", "FILE://", "file://LOCALHOST"):
        uri = prefix + path
        lsp = start("--lsp")
        lsp.raw({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
        lsp.wait(lambda m: m.get("id") == 1)
        lsp.raw({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {"textDocument": {
            "uri": uri, "text": "import sibling;\nint n=sibling.Get()+Missing;\n", "version": 1}}})
        msg = lsp.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == uri)
        errors = msg["params"]["diagnostics"]
        assert len(errors) == 1 and "Missing" in errors[0]["message"] and errors[0]["range"]["start"]["line"] == 1, errors
        lsp.raw({"jsonrpc": "2.0", "id": 2, "method": "shutdown"})
        lsp.wait(lambda m: m.get("id") == 2)
        lsp.raw({"jsonrpc": "2.0", "method": "exit"})
        lsp.exit_cleanly()


def check_zero_based_dap(dap, root, library):
    script = root / "zero-based.nc"
    script.write_text("int step=1;\nstep=2;\nstep=3;\nstep=4;\nprint(step);\n", encoding="utf-8")
    assert dap.response(dap.request("initialize", {"linesStartAt1": False, "columnsStartAt1": False}))["success"]
    reply = launch(dap, script, library, [{"line": 3}])
    assert reply["body"]["breakpoints"] == [{"verified": True, "line": 3}], reply
    dap.response(dap.request("configurationDone"))
    dap.stop("breakpoint")
    frame = dap.response(dap.request("stackTrace"))["body"]["stackFrames"][0]
    assert (frame["line"], frame["column"]) == (3, 0), frame
    value = dap.response(dap.request("evaluate", {"expression": "step"}))["body"]["result"]
    assert value == "3", value
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_source_steps(dap, root, library, name, source, expected, non_executable=()):
    script = root / (name + ".nc")
    script.write_text(source, encoding="utf-8")
    initialize(dap)
    lines = [expected[0]] + list(non_executable)
    reply = launch(dap, script, library, [{"line": n} for n in lines])
    states = reply["body"]["breakpoints"]
    assert [bp["verified"] for bp in states] == [True] + [False] * len(non_executable), states
    dap.response(dap.request("configurationDone"))
    actual = []
    while True:
        event = dap.wait(lambda m: m.get("event") in ("stopped", "terminated"))
        if event["event"] == "terminated":
            break
        frames = dap.response(dap.request("stackTrace"))["body"]["stackFrames"]
        actual.append(frames[0]["line"])
        assert len(actual) <= len(expected), (name, actual)
        assert dap.response(dap.request("next"))["success"]
    assert actual == expected, (name, actual)
    dap.exit_cleanly()


def check_step_out_on_caller_line(dap, root, library):
    script = root / "step-out.nc"
    script.write_text(
        "int Inner(int x){return x+1;}\n"
        "int Outer(int x){return x*2;}\n"
        "void Show(){print(1);}\n"
        "int n=0;\n"
        "n=Outer(Inner(1));\n"
        "n=Inner(2)+Inner(3);\n"
        "Show(); n=Outer(n);\n"
        "Show();\n"
        "print(n);\n", encoding="utf-8")
    initialize(dap)
    reply = launch(dap, script, library, [{"line": line} for line in (5, 6, 7, 8)])
    assert all(bp["verified"] for bp in reply["body"]["breakpoints"]), reply

    def stop_at(command, line, reason="step"):
        assert dap.response(dap.request(command))["success"]
        dap.stop(reason)
        frame = dap.response(dap.request("stackTrace"))["body"]["stackFrames"][0]
        assert frame["line"] == line, (command, line, frame)
        return frame["id"]

    # 복귀 후 남은 호출로 들어갈 수 있어야 한다. 같은 줄의 중단점을 다시 밟지는 않는다.
    stop_at("configurationDone", 5, "breakpoint")
    stop_at("stepIn", 1)
    stop_at("stepOut", 5)
    stop_at("stepIn", 2)
    stop_at("continue", 6, "breakpoint")
    stop_at("stepIn", 1)
    stop_at("stepOut", 6)
    second = stop_at("stepIn", 1)
    arg = dap.response(dap.request("evaluate", {"expression": "x", "frameId": second}))
    assert arg["body"]["result"] == "3", arg
    stop_at("continue", 7, "breakpoint")
    stop_at("stepIn", 3)
    stop_at("stepOut", 7)
    stop_at("next", 8, "breakpoint")
    stop_at("stepIn", 3)
    caller = stop_at("stepOut", 9)
    value = dap.response(dap.request("evaluate", {"expression": "n", "frameId": caller}))
    assert value["body"]["result"] == "14", value
    assert dap.response(dap.request("continue"))["success"]
    assert dap.wait(lambda m: m.get("event") in ("stopped", "terminated"))["event"] == "terminated"
    dap.exit_cleanly()


def check_lambda_end(dap, root, library):
    check_source_steps(dap, root, library, "lambda-end",
                       "int n=1;\nfn(int)->int f=fn(int v)->int {\n return v+1;\n};\n"
                       "n=f(n);\nn+=1;\nprint(n);\n", [2, 4, 5, 6, 7], (1,))


def check_lambda_factory(dap, root, library):
    # return이 람다를 바로 돌려주면 닫는 중괄호에는 생성 함수의 명령만 남는다.
    check_source_steps(dap, root, library, "lambda-factory",
                       "fn()->int Make(){\nreturn fn()->int {\nreturn 7;\n};\n}\n"
                       "fn()->int f=Make();\nprint(f());\n", [2, 6, 7], (4,))


def check_switch_lines(dap, root, library):
    check_source_steps(dap, root, library, "switch-lines",
                       "int a=1;\nswitch (a)\n{\ncase 1:\n a+=1;\ndefault:\n a+=10;\n}\nprint(a);\n",
                       [2, 5, 9], (3, 6))


def check_switch_effect(dap, root, library):
    script = root / "switch-effect.nc"
    script.write_text("int a=1;\nswitch (\n ++a\n)\n{\ncase 2:\n a+=10;\n}\nprint(a);\n", encoding="utf-8")
    initialize(dap)
    reply = launch(dap, script, library, [{"line": 2}])
    assert reply["body"]["breakpoints"][0]["verified"], reply
    dap.response(dap.request("configurationDone"))
    stops = []
    while True:
        event = dap.wait(lambda m: m.get("event") in ("stopped", "terminated"))
        if event["event"] == "terminated":
            break
        frame = dap.response(dap.request("stackTrace"))["body"]["stackFrames"][0]
        stops.append((frame["line"], evaluate(dap, "a")["result"]))
        assert len(stops) <= 4, stops
        assert dap.response(dap.request("next"))["success"]
    assert stops == [(2, "1"), (3, "1"), (7, "2"), (9, "12")], stops
    dap.exit_cleanly()


def check_concat_lines(dap, root, library):
    script = root / "concat-lines.nc"
    script.write_text("""struct S{int n;};
list<S> a=[S(1)];
list<S> bad=null;
list<S> result=a
    .concat(a)
    .concat(bad);
print(result.len());
""", encoding="utf-8")
    initialize(dap)
    points = launch(dap, script, library, [{"line": 5}, {"line": 6}])["body"]["breakpoints"]
    assert [(p["line"], p["verified"]) for p in points] == [(5, True), (6, True)], points
    dap.response(dap.request("configurationDone"))
    for reason, line in (("breakpoint", 5), ("breakpoint", 6), ("exception", 6)):
        dap.stop(reason)
        stack = dap.response(dap.request("stackTrace"))["body"]["stackFrames"]
        assert len(stack) == 1 and stack[0]["line"] == line, stack
        if reason == "breakpoint":
            assert dap.response(dap.request("continue"))["success"]
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_switch_fault(dap, root, library):
    script = root / "switch-fault.nc"
    script.write_text("int n=0;\nswitch (\n 1/n\n){case 1:print(n);}\n", encoding="utf-8")
    initialize(dap)
    points = launch(dap, script, library, [{"line": 2}, {"line": 3}])["body"]["breakpoints"]
    assert [(p["line"], p["verified"]) for p in points] == [(2, True), (3, True)], points
    dap.response(dap.request("configurationDone"))
    for reason, line in (("breakpoint", 2), ("breakpoint", 3), ("exception", 3)):
        dap.stop(reason)
        frame = dap.response(dap.request("stackTrace"))["body"]["stackFrames"][0]
        assert frame["line"] == line, frame
        if reason == "breakpoint":
            assert dap.response(dap.request("continue"))["success"]
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def stopped_locals(dap, root, library, name, body, declarations=""):
    source = declarations + "void Inspect(){\n" + body
    line = len(source.splitlines())
    script = root / (name + ".nc")
    script.write_text(source + "}\nInspect();\n", encoding="utf-8")
    initialize(dap)
    reply = launch(dap, script, library, [{"line": line}])
    assert reply["body"]["breakpoints"][0]["verified"], reply
    dap.response(dap.request("configurationDone"))
    dap.stop("breakpoint")
    return children(dap, 1000)


def evaluate(dap, name, frame=0, context="watch"):
    reply = dap.response(dap.request("evaluate", {"expression": name, "frameId": frame, "context": context}))
    assert reply["success"], reply
    return reply["body"]


def check_requested_globals(dap, root, library):
    script = root / "requested-globals.nc"
    # 전역 수가 지역 스냅샷 한도를 넘어도 선언 순서와 관계없이 이름으로 직접 찾는다.
    source = "list<int> data=[7,8];\nint score=41;\n" + scalar_declarations(1400)
    source += "void Inspect(int count){\n int local=3;\n score+=1;\n data[0]=9;\n print(local);\n}\nInspect(1);\n"
    script.write_text(source, encoding="utf-8")
    initialize(dap)
    points = [{"line": source.splitlines().index(line) + 1} for line in (" score+=1;", " print(local);")]
    reply = launch(dap, script, library, points)
    assert all(p["verified"] for p in reply["body"]["breakpoints"]), reply
    dap.response(dap.request("configurationDone"))
    for score, first in (("41", "7"), ("42", "9")):
        dap.stop("breakpoint")
        assert set(children(dap, 1000)) == {"count", "local"}
        assert not children(dap, 1001)
        assert evaluate(dap, "score")["result"] == score
        assert evaluate(dap, "score", context="repl")["result"] == "not available"
        assert evaluate(dap, " g0 ", context="hover")["result"] == "0"
        assert evaluate(dap, "g1399")["result"] == "1399"
        assert evaluate(dap, "data", frame=63)["result"] == "not available"
        assert evaluate(dap, "score+1")["result"] == "not available"
        ref = evaluate(dap, "data")["variablesReference"]
        assert ref and evaluate(dap, "data", context="hover")["variablesReference"] == ref
        assert children(dap, ref)["[0]"]["value"] == first
        assert set(children(dap, 1000)) == {"count", "local"}
        assert dap.response(dap.request("continue"))["success"]
    dap.wait(lambda m: m.get("event") == "terminated")
    dap.exit_cleanly()


def children(dap, reference):
    assert reference > 0, reference
    reply = dap.response(dap.request("variables", {"variablesReference": reference}))
    return {item["name"]: item for item in reply["body"]["variables"]}


def check_shallow_aliases(dap, root, library):
    declarations = """import system;
fn()->int Make(int x){return fn()->int{return x;};}
"""
    variables = stopped_locals(dap, root, library, "depth-aliases", """fn()->int f=Make(3);
set<int> a=set<int>([1,2]);
list<list<list<list<fn()->int>>>> callbacks=[[[[f]]]];
list<list<list<list<set<int>>>>> sets=[[[[a]]]];
print(f()+a.len());
""", declarations)
    for name in ("callbacks", "sets"):
        node = variables[name]
        for _ in range(4):
            node = children(dap, node["variablesReference"])["[0]"]
        assert not node["variablesReference"], node
    assert children(dap, variables["f"]["variablesReference"])["x"]["value"] == "3"
    values = children(dap, variables["a"]["variablesReference"])
    assert {v["value"] for v in values.values()} == {"1", "2"}, values
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_partially_expanded_aliases(dap, root, library):
    declarations = """import system;
fn()->int Make(list<int> x){return fn()->int{return x[0];};}
"""
    variables = stopped_locals(dap, root, library, "partial-aliases", """list<list<list<fn()->int>>> callbacks=[[[Make([42])]]];
list<list<list<list<set<int>>>>> sets=[[[[set<int>([11,22])]]]];
fn()->int f=callbacks[0][0][0];
list<set<int>> a=sets[0][0][0];
print(f()+a[0].len());
""", declarations)
    for name, child in (("callbacks", "x"), ("sets", "[0]")):
        node = variables[name]
        for _ in range(3):
            node = children(dap, node["variablesReference"])["[0]"]
        assert not children(dap, node["variablesReference"])[child]["variablesReference"], node
    capture = children(dap, variables["f"]["variablesReference"])["x"]
    assert children(dap, capture["variablesReference"])["[0]"]["value"] == "42"
    row = children(dap, variables["a"]["variablesReference"])["[0]"]
    assert {item["value"] for item in children(dap, row["variablesReference"]).values()} == {"11", "22"}
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_snapshot_names(dap, root, library):
    source = ('list<string> big=[];\nbig.resize(16,"' + 'a' * 4096 + '");\n'
              'int answer=42;\nstring label="ready";\nprint(answer);\n')
    variables = stopped_locals(dap, root, library, "snapshot-names", source)
    assert variables["answer"]["value"] == "42", variables.keys()
    assert variables["label"]["value"] == '"ready"', variables["label"]
    items = children(dap, variables["big"]["variablesReference"])
    assert items["[15]"]["value"] == '"' + 'a' * (4096 - 5) + '..."', len(items["[15]"]["value"])
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_snapshot_roots(dap, root, library):
    script = root / "snapshot-roots.nc"
    script.write_text("""void Step(int turn,string player){
 list<list<int>> board=[];
 for(int y in 0,16){list<int> r=[];r.resize(64,y);board.append(r);}
 int score=turn*2;
 print(score);
}
Step(9,"unit");
""", encoding="utf-8")
    initialize(dap)
    reply = launch(dap, script, library, [{"line": 5}])
    assert reply["body"]["breakpoints"][0]["verified"], reply
    dap.response(dap.request("configurationDone"))
    dap.stop("breakpoint")
    variables = children(dap, 1000)
    assert set(variables) == {"board", "score", "turn", "player"}, variables.keys()
    assert variables["board"]["variablesReference"], variables["board"]
    for name, expected in (("score", "18"), ("turn", "9"), ("player", '"unit"')):
        assert variables[name]["value"] == expected, variables[name]
        for context in ("watch", "hover"):
            args = {"expression": name, "frameId": 0, "context": context}
            result = dap.response(dap.request("evaluate", args))["body"]["result"]
            assert result == expected, (context, name, result)
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_struct_snapshot(dap, root, library):
    script = root / "struct-board.nc"
    script.write_text("""struct Game { list<list<int>> board; int gold; string hero; };
void Step(Game w){
 print(w.gold);
 print(w.board[32][0]);
}
list<list<int>> grid=[];
for(int y in 0,32){list<int> r=[];r.resize(32,y);grid.append(r);}
Game state=Game(grid,77,"Ada");
Step(state);
""", encoding="utf-8")

    def check_fields(value):
        fields = children(dap, value["variablesReference"])
        assert list(fields) == ["board", "gold", "hero"], fields
        assert fields["gold"]["value"] == "77" and fields["hero"]["value"] == '"Ada"', fields
        board = children(dap, fields["board"]["variablesReference"])
        assert board["..."]["value"] == "1 more items", board.keys()
        # 구조체와 세 필드가 네 칸을 쓴다. 30행을 펼치면 마지막 행에 원소 29개가 들어간다.
        row = children(dap, board["[30]"]["variablesReference"])
        assert row["[28]"]["value"] == "30" and row["..."]["value"] == "3 more items", row

    initialize(dap)
    launch(dap, script, library, [{"line": 3}])
    dap.response(dap.request("configurationDone"))
    dap.stop("breakpoint")
    check_fields(children(dap, 1000)["w"])
    check_fields(evaluate(dap, "state"))
    assert dap.response(dap.request("continue"))["success"]
    dap.stop("exception")
    check_fields(children(dap, 1000)["w"])
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_struct_text(dap, root, library):
    declarations = "struct Profile { list<string> notes; string hero; };\n"
    source = ('Profile p=Profile([],"Ada");\n'
              'p.notes.resize(16,"' + "a" * 4096 + '");\nprint(p.hero);\n')
    variables = stopped_locals(dap, root, library, "struct-text", source, declarations)
    fields = children(dap, variables["p"]["variablesReference"])
    assert fields["hero"]["value"] == '"Ada"', fields
    notes = children(dap, fields["notes"]["variablesReference"])
    assert notes["[15]"]["value"] == '"' + "a" * 4093 + '..."'
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_struct_shares(dap, root, library):
    # 안쪽 구조체가 남는 칸을 재분배할 때 바깥 필드에서 먼저 펼친 별칭은 그대로 남는다.
    declarations = """struct Boards { list<list<int>> left; list<list<int>> right; list<int> alias; };
struct Game { list<int> first; Boards boards; int gold; };
list<list<int>> Grid(){
 list<list<int>> grid=[];
 for(int y in 0,32){list<int> r=[];r.resize(32,y);grid.append(r);}
 return grid;
}
list<int> icon=[7];
"""
    variables = stopped_locals(dap, root, library, "struct-shares", """Game w=Game(icon,Boards(Grid(),Grid(),icon),77);
print(w.gold);
""", declarations)
    fields = children(dap, variables["w"]["variablesReference"])
    assert fields["gold"]["value"] == "77", fields
    assert children(dap, fields["first"]["variablesReference"])["[0]"]["value"] == "7"
    boards = children(dap, fields["boards"]["variablesReference"])
    assert boards["alias"]["value"].endswith("[shared]") and not boards["alias"]["variablesReference"], boards
    sizes = []
    for name in ("left", "right"):
        rows = children(dap, boards[name]["variablesReference"])
        assert "[15]" in rows and "[16]" not in rows, rows.keys()
        sizes.append(len(children(dap, rows["[15]"]["variablesReference"])) - 1)
    # 두 보드에 남은 1,016칸을 고르게 나누고, 각 보드에서 완전한 15행과 마지막 행의 한 칸을 뺀다.
    assert sizes == [12, 12], sizes
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_nested_inventory(dap, root, library, small_frame=False):
    fields = ["list<int> slots", "list<int> stash", "list<int> gems", "map<string,int> coins"]
    # 작은 프레임은 144칸만 쓴다. 맵을 먼저 선언해 키의 문자열 공간도 검사한다.
    if small_frame:
        fields.reverse()
    declarations = "struct Bag { " + "; ".join(fields) + "; };\n" + """struct Player { string name; int hp; Bag bag; };
Player Make(){
 Player p;
 p.name="Ada"; p.hp=77;
 p.bag.slots=[]; p.bag.slots.resize(20,7);
 p.bag.stash=[]; p.bag.stash.resize(12,8);
 p.bag.gems=[4,5]; p.bag.coins={"k0":0,"k1":1,"k2":2};
 return p;
}
"""
    size = 8 if small_frame else 32
    extra = "".join(f"list<int> extra{i}=[1];\n" for i in range(13)) if small_frame else ""
    source = (extra + "list<list<int>> board=[];\n"
              f"for(int y in 0,{size}){{list<int> r=[];r.resize({size},y);board.append(r);}}\n"
              "Player hero=Make();\nprint(hero.hp);\n")
    variables = stopped_locals(dap, root, library, f"inventory-{size}", source, declarations)
    for hero in (variables["hero"], evaluate(dap, "hero")):
        player = children(dap, hero["variablesReference"])
        bag = children(dap, player["bag"]["variablesReference"])
        for name, count in (("slots", 20), ("stash", 12), ("gems", 2)):
            items = children(dap, bag[name]["variablesReference"])
            assert list(items) == [f"[{i}]" for i in range(count)], (name, items.keys())
        coins = children(dap, bag["coins"]["variablesReference"])
        assert {k: v["value"] for k, v in coins.items()} == {f'["k{i}"]': str(i) for i in range(3)}, coins
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_snapshot_redistribution(dap, root, library):
    # 1,018칸. 첫 재분배에서 두 번째 목록이 다 쓰지 않은 공간도 첫 목록에 돌려준다.
    lengths = [64, 52] + [49] * 18
    source = "".join(f"list<int> a{i}=[];a{i}.resize({n},{i});\n" for i, n in enumerate(lengths))
    variables = stopped_locals(dap, root, library, "redistribution", source + "print(1);\n")
    for i, n in enumerate(lengths):
        items = children(dap, variables[f"a{i}"]["variablesReference"])
        assert len(items) == n and items[f"[{n-1}]"]["value"] == str(i), items.keys()
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_redistributed_alias(dap, root, library):
    # 처음에는 뒤쪽 필드에서만 보인 목록을 앞쪽 필드가 추가 공간으로 먼저 펼친다.
    declarations = """struct Pair { list<list<int>> rows; list<list<int>> tray; };
list<int> icon=[9];
list<list<int>> grid=[];
for(int y in 0,16){list<int> r=[];r.resize(32,y);grid.append(r);}
grid.append(icon);
"""
    variables = stopped_locals(dap, root, library, "redistributed-alias",
                               "Pair pair=Pair(grid,[icon]);\nprint(1);\n", declarations)
    pair = children(dap, variables["pair"]["variablesReference"])
    row = children(dap, pair["rows"]["variablesReference"])["[16]"]
    assert children(dap, row["variablesReference"])["[0]"]["value"] == "9"
    alias = children(dap, pair["tray"]["variablesReference"])["[0]"]
    assert alias["value"].endswith("[shared]") and not alias["variablesReference"], alias
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_snapshot_lists(dap, root, library):
    source = "".join(f"list<int> g{i}=[];g{i}.resize(40,{i});\n" for i in range(60))
    variables = stopped_locals(dap, root, library, "snapshot-lists", source + "print(1);\n")
    assert len(variables) == 60, variables.keys()
    sizes = []
    for i in range(60):
        items = children(dap, variables[f"g{i}"]["variablesReference"])
        assert items["[0]"]["value"] == str(i), items
        sizes.append(len(items) - 1)
        assert items["..."]["value"] == f"{40 - sizes[-1]} more items", items
    assert sum(sizes) == 1024 - 60 and max(sizes) - min(sizes) <= 1, sizes
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_snapshot_spare(dap, root, library):
    # 큰 목록을 먼저 만나도 뒤의 작은 목록이 쓰지 않은 칸과 문자열 바이트를 돌려받는다.
    source = ('list<list<string>> rows=[];\n'
              'for(int y in 0,15){list<string> r=[];r.resize(64,"' + 'a' * 60 + '");rows.append(r);}\n'
              'list<int> small=[7];\nprint(small[0]);\n')
    variables = stopped_locals(dap, root, library, "snapshot-spare", source)
    rows = children(dap, variables["rows"]["variablesReference"])
    assert len(rows) == 15 and "[14]" in rows, list(rows)
    last = children(dap, rows["[14]"]["variablesReference"])
    assert last["[63]"]["value"] == '"' + "a" * 60 + '"', last.get("[63]")
    assert children(dap, variables["small"]["variablesReference"])["[0]"]["value"] == "7"
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def scalar_declarations(count):
    return "".join(f"int g{i}={i};\n" for i in range(count))


def check_snapshot_overflow(dap, root, library):
    # 생략된 지역 변수가 같은 이름의 전역으로 잘못 해석되면 안 된다.
    source = scalar_declarations(1027) + " print(g0);\n"
    variables = stopped_locals(dap, root, library, "snapshot-overflow", source,
                               "int g1026=-1;\nint globalOnly=17;\n")
    assert len(variables) == 1024 and variables["g0"]["value"] == "0", len(variables)
    assert list(variables)[-1] == "..." and variables["..."]["value"] == "4 more variables", variables.get("...")
    assert "g1026" not in variables
    assert evaluate(dap, "g1026")["result"] == "1026"
    assert evaluate(dap, "globalOnly")["result"] == "17"
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_snapshot_exact(dap, root, library):
    variables = stopped_locals(dap, root, library, "snapshot-exact", scalar_declarations(1024) + "print(g0);\n")
    assert len(variables) == 1024 and "..." not in variables and "g0" in variables, len(variables)
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_map_snapshot_limit(dap, root, library):
    source = 'map<int,string> m={1:"hello"};\n'
    # 자식 수집 순서와 무관하게 펼칠 수 있는 값 노드를 1개만 남긴다.
    source += scalar_declarations(1022) + "print(m.len());\n"
    variables = stopped_locals(dap, root, library, "map-budget", source)
    value = children(dap, variables["m"]["variablesReference"])["[1]"]
    assert (value["type"], value["value"]) == ("unavailable", "<snapshot limit>"), value
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_map_key_budget(dap, root, library):
    source = 'map<string,int> m={"left":1,"right":2};\n'
    source += "".join(f'string s{i}="' + 'a' * 4096 + '";\n' for i in range(16))
    source += "print(m.len());\n"
    variables = stopped_locals(dap, root, library, "map-keys", source)
    entries = children(dap, variables["m"]["variablesReference"])
    assert set(entries) == {'["..."] #1', '["..."] #2'}, entries
    assert {entry["value"] for entry in entries.values()} == {"1", "2"}
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_long_function_name(dap, root, library):
    caller = "A" * 4087
    inner = "B" * 4200
    module = library / "longnames.nc"
    module.write_text("int " + inner + "(){\n int x=0;\n return 1/x;\n}\npublic int " + caller +
                      "(){\n return " + inner + "();\n}", encoding="utf-8")
    entry = root / "long-entry.nc"
    entry.write_text("import longnames as data;\nprint(data." + caller + "());", encoding="utf-8")
    initialize(dap)
    launch(dap, entry, library)
    reply = dap.response(dap.request("setBreakpoints", {"source": {"path": str(module)}, "breakpoints": [{"line": 3}]}))
    assert reply["body"]["breakpoints"][0]["verified"], reply
    dap.response(dap.request("configurationDone"))
    for reason in ("breakpoint", "exception"):
        dap.stop(reason)
        frames = dap.response(dap.request("stackTrace"))["body"]["stackFrames"]
        assert frames[0]["name"] == inner[:4093] + "..." and frames[1]["name"] == caller, frames
        if reason == "breakpoint":
            assert dap.response(dap.request("continue"))["success"]
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_capture_budget(dap, root, library):
    declarations = "fn()->int Make(int a,int b,int c,int d){return fn()->int{return a+b+c+d;};}\n"
    source = "fn()->int f=Make(1,2,3,4);\n"
    # 자식 수집 순서와 무관하게 펼칠 수 있는 값 노드를 2개만 남긴다.
    source += scalar_declarations(1021) + "print(f());\n"
    variables = stopped_locals(dap, root, library, "capture-budget", source, declarations)
    names = children(dap, variables["f"]["variablesReference"])
    assert names["..."]["value"] == "2 more captures" and len(names) == 3, names
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_vector_capture_budget(dap, root, library):
    declarations = "fn()->float Make(Vector2 pos){return fn()->float{return pos.x;};}\n"
    source = "fn()->float f=Make(Vector2(3,2));\n"
    # 자식 수집 순서와 무관하게 펼칠 수 있는 값 노드를 1개만 남긴다.
    source += scalar_declarations(1022) + "print(f());\n"
    variables = stopped_locals(dap, root, library, "vector-capture-budget", source, declarations)
    pos = children(dap, variables["f"]["variablesReference"])["pos"]
    assert (pos["type"], pos["value"], pos["variablesReference"]) == ("Vector2", "(3, 2)", 0), pos
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_quaternion_components(dap, root, library):
    declarations = """struct Pose { Quaternion rotation; };
Quaternion globalQ=Quaternion(5,6,7,8);
fn()->float Make(Quaternion captured){return fn()->float{return captured.w;};}
"""
    variables = stopped_locals(dap, root, library, "quaternion", """Quaternion q=Quaternion(1,2,3,4);
Vector4 v=Vector4(1,2,3,4);
Pose pose=Pose(q);
list<Quaternion> values=[q];
array<Quaternion> rotations=array<Quaternion>(1);
fn()->float f=Make(q);
print(q.w);
""", declarations)

    def child(name, key):
        return children(dap, variables[name]["variablesReference"])[key]

    def check(row, kind, names, values):
        assert row["type"] == kind, row
        assert row.get("value", row.get("result")) == "(" + ", ".join(values) + ")", row
        components = children(dap, row["variablesReference"])
        assert list(components) == list(names), components
        for name, value in zip(names, values):
            component = components[name]
            assert (component["type"], component["value"], component["variablesReference"]) == (
                "float", value, 0), component

    for row in (variables["q"], child("pose", "rotation"), child("values", "[0]"), child("f", "captured")):
        check(row, "Quaternion", "wxyz", "1234")
    check(child("rotations", "[0]"), "Quaternion", "wxyz", "1000")
    check(evaluate(dap, "globalQ"), "Quaternion", "wxyz", "5678")
    check(variables["v"], "Vector4", "xyzw", "1234")
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_boxed_capture_depth(dap, root, library):
    declarations = """fn()->float Make(){
 Vector2 pos=Vector2(1,2);
 pos.x=3;
 Vector3 dir=Vector3(6,7,8);
 Vector4 color=Vector4(1,2,3,4);
 list<int> tags=[9];
 return fn()->float {pos.x+=1;return pos.x+dir.y+color.w+float(tags[0]);};
}
"""
    variables = stopped_locals(dap, root, library, "boxed-capture", """fn()->float f=Make();
list<list<list<fn()->float>>> rows=[[[f]]];
list<Vector2> one=[Vector2(4,5)];
print(f());
""", declarations)
    nested = variables["rows"]
    for _ in range(3):
        nested = children(dap, nested["variablesReference"])["[0]"]
    for function in (nested, variables["f"]):
        captures = children(dap, function["variablesReference"])
        for name, values in (("pos", "32"), ("dir", "678"), ("color", "1234")):
            vector = captures[name]
            assert vector["type"] == f"Vector{len(values)}", vector
            assert vector["value"] == "(" + ", ".join(values) + ")", vector
            components = children(dap, vector["variablesReference"])
            assert list(components) == list("xyzw"[:len(values)]), components
            for component, value in zip(components.values(), values):
                assert (component["type"], component["value"], component["variablesReference"]) == (
                    "float", value, 0), component
        assert (captures["tags"]["variablesReference"] == 0) == (function is nested), captures
    assert children(dap, variables["one"]["variablesReference"])["[0]"]["value"] == "(4, 5)"
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_captured_values(dap, root, library):
    declarations = """enum Mode{Idle,Busy=3};
struct Box{int left;int right;};
fn()->int Make(int count){
 Mode mode=Mode.Busy;
 string label="set";
 string missing=null;
 Box box=Box(5,9);
 list<int> values=[7,8];
 return fn()->int {
  if(missing==null) return count+int(mode)+label.len()+box.left+values.len();
  return 0;
 };
}
"""
    variables = stopped_locals(dap, root, library, "captures", """fn()->int f=Make(10);
print(f());
""", declarations)
    captures = children(dap, variables["f"]["variablesReference"])
    assert set(captures) == {"count", "mode", "label", "missing", "box", "values"}, captures
    for name, kind, value in (("count", "int", "10"), ("mode", "Mode", "Mode.Busy (3)"),
                              ("label", "string", '"set"'), ("missing", "string", "null"),
                              ("box", "Box", "Box"), ("values", "list<int>", "list(2)")):
        assert (captures[name]["type"], captures[name]["value"]) == (kind, value), captures[name]
    box = children(dap, captures["box"]["variablesReference"])
    assert {k: v["value"] for k, v in box.items()} == {"left": "5", "right": "9"}, box
    assert children(dap, captures["values"]["variablesReference"])["[0]"]["value"] == "7"
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_collection_values(dap, root, library):
    declarations = r'''import system;
enum Mode{Idle,Busy=3};
'''
    variables = stopped_locals(dap, root, library, "collections", r'''set<int> numbers=set<int>([1,2,3]);
set<Mode> modes=set<Mode>([Mode.Idle,Mode.Busy]);
set<string> strings=set<string>(["set","null"]);
set<int> many=set<int>();
for(int i in 0,67) many.add(i);
array<Mode> states=array<Mode>(2);
states[1]=Mode.Busy;
map<string,int> names={"a\"b":1,"c\\d\n":2};
print(numbers.len());
''', declarations)
    for name, expected in (("numbers", {"1", "2", "3"}), ("modes", {"Mode.Idle (0)", "Mode.Busy (3)"}),
                           ("strings", {'"set"', '"null"'})):
        elements = children(dap, variables[name]["variablesReference"])
        assert {item["value"] for item in elements.values()} == expected, elements
    many = children(dap, variables["many"]["variablesReference"])
    assert len(many) == 65 and many["..."]["value"] == "3 more items", many
    assert variables["states"]["value"] == "array<Mode>(2)", variables["states"]
    assert children(dap, variables["states"]["variablesReference"])["[1]"]["value"] == "Mode.Busy (3)"
    keys = children(dap, variables["names"]["variablesReference"])
    assert set(keys) == {r'["a\"b"]', r'["c\\d\n"]'}, keys
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_nan_display(dap, root, library):
    variables = stopped_locals(dap, root, library, "nan-display", """float z=0.0;
float n=z/z;
Vector3 v=Vector3(n,1.0,-n);
array<float> numbers=array<float>(1);
numbers[0]=n;
array32<float> small=array32<float>(1);
small[0]=-n;
array<Vector3> vectors=array<Vector3>(1);
vectors[0]=v;
print(n);
""")
    assert variables["n"]["value"] == "nan", variables["n"]
    assert variables["v"]["value"] == "(nan, 1, nan)", variables["v"]
    for name, expected in (("numbers", "nan"), ("small", "nan"), ("vectors", "(nan, 1, nan)")):
        values = children(dap, variables[name]["variablesReference"])
        assert values["[0]"]["value"] == expected, values
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_stack_pages(dap, root, library):
    script = root / "stack-pages.nc"
    script.write_text("int F(int n){\n if(n==0){\n  return 1;\n }\n return n+F(n-1);\n}\nprint(F(4));\n", encoding="utf-8")
    initialize(dap)
    launch(dap, script, library, [{"line": 3}])
    dap.response(dap.request("configurationDone"))
    dap.stop("breakpoint")
    frames = dap.response(dap.request("stackTrace"))["body"]["stackFrames"]
    assert len(frames) == 6, frames
    for args, expected in (({"startFrame": 2, "levels": 2}, frames[2:4]),
                           ({"startFrame": 4, "levels": 0}, frames[4:]),
                           ({"startFrame": 5, "levels": 2**31-1}, frames[5:]),
                           ({"levels": 1}, frames[:1]), ({"startFrame": 6}, []), ({"startFrame": 2**31-1}, [])):
        page = dap.response(dap.request("stackTrace", args))["body"]
        assert page["totalFrames"] == len(frames) and page["stackFrames"] == expected, (args, page)
    for args in ({"startFrame": -1}, {"levels": -1}, {"levels": "2"}):
        assert not dap.response(dap.request("stackTrace", args))["success"], args
    scopes = dap.response(dap.request("scopes", {"frameId": frames[2]["id"]}))["body"]["scopes"]
    assert children(dap, scopes[0]["variablesReference"])["n"]["value"] == "2"
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_unknown_dap_line(dap, root, library):
    script = root / "tall.nc"
    script.write_text("print(Far(0));\n" + "\n" * 65535 + "int Far(int z){return 100/z;}\n", encoding="utf-8")
    initialize(dap)
    launch(dap, script, library)
    dap.response(dap.request("configurationDone"))
    dap.stop("exception")
    frames = dap.response(dap.request("stackTrace"))["body"]["stackFrames"]
    unknown = frames[0]
    assert "Far" in unknown["name"] and "tall.nc:?" in unknown["name"], frames
    assert "source" not in unknown and (unknown["line"], unknown["column"]) == (0, 0), frames
    assert frames[1]["line"] == 1 and Path(frames[1]["source"]["path"]).resolve() == script.resolve(), frames
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_null_display(dap, root, library):
    script = root / "null-display.nc"
    script.write_text('string missing=null;\nstring noneText="none";\nstring nullText="null";\n'
                      'string empty="";\nlist<string> values=[null,"none","null",""];\nprint(values.len());\n', encoding="utf-8")
    initialize(dap)
    launch(dap, script, library, [{"line": 6}])
    dap.response(dap.request("configurationDone"))
    dap.stop("breakpoint")
    expected = ["null", '"none"', '"null"', '""']
    for name, display in zip(("missing", "noneText", "nullText", "empty"), expected):
        watch = dap.response(dap.request("evaluate", {"expression": name}))["body"]
        assert watch["result"] == display, watch
    ref = dap.response(dap.request("evaluate", {"expression": "values"}))["body"]["variablesReference"]
    children = dap.response(dap.request("variables", {"variablesReference": ref}))["body"]["variables"]
    assert [v["value"] for v in children] == expected, children
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_omitted_children(dap, root, library):
    script = root / "omitted.nc"
    fields = "".join(f"int score{i};" for i in range(66))
    script.write_text(f"struct Wide{{{fields}}};\n"
                      "struct Tiny{int score;};\nWide wide;\nwide.score64=964;\n"
                      "list<Tiny> rows=[];\nfor(int i in 0,67) rows.append(Tiny(i));\n"
                      "print(wide.score64);\n", encoding="utf-8")
    initialize(dap)
    launch(dap, script, library, [{"line": 7}])
    dap.response(dap.request("configurationDone"))
    dap.stop("breakpoint")
    for name, final, omitted in (("wide", "score63", "2 more items"), ("rows", "[63]", "3 more items")):
        watch = dap.response(dap.request("evaluate", {"expression": name, "frameId": 0}))
        ref = watch["body"]["variablesReference"]
        children = dap.response(dap.request("variables", {"variablesReference": ref}))["body"]["variables"]
        assert len(children) == 65 and children[-2]["name"] == final, children
        assert (children[-1]["name"], children[-1]["value"], children[-1]["variablesReference"]) == ("...", omitted, 0), children[-1]
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_module_frame_globals(dap, root, library):
    entry, a, b = root / "module-scopes.nc", library / "scope_a.nc", library / "scope_b.nc"
    entry.write_text('import scope_a;\nint offset=9;\nint entryOnly=19;\nprint(scope_a.Read()+offset);\n', encoding="utf-8")
    a.write_text('import scope_b;\nint offset=300;\nint aOnly=301;\n'
                 'public int Read(){\n int observed=offset;\n return scope_b.Read()+observed;\n}\n', encoding="utf-8")
    b.write_text('int offset=500;\nint bOnly=501;\n'
                 'int Shadow(){\n int offset=700;\n return offset;\n}\n'
                 'public int Read(){\n int observed=offset;\n return Shadow()+observed;\n}\n', encoding="utf-8")
    initialize(dap)
    launch(dap, entry, library)
    reply = dap.response(dap.request("setBreakpoints", {"source": {"path": str(b)}, "breakpoints": [{"line": 5}]}))
    assert reply["body"]["breakpoints"][0]["verified"], reply
    dap.response(dap.request("configurationDone"))
    dap.stop("breakpoint")
    frames = dap.response(dap.request("stackTrace"))["body"]["stackFrames"]
    # 같은 정지 시점의 호출자들을 선택해 프레임마다 같은 이름이 어느 선언을 가리키는지 확인한다.
    expected = [(b, 5, {"offset": "700", "bOnly": "501"}),
                (b, 9, {"offset": "500", "bOnly": "501", "observed": "500"}),
                (a, 6, {"offset": "300", "aOnly": "301", "observed": "300"}),
                (entry, 4, {"offset": "9", "entryOnly": "19"})]
    assert len(frames) == len(expected), frames
    for frame, (path, line, values) in zip(frames, expected):
        assert Path(frame["source"]["path"]).samefile(path) and frame["line"] == line, frame
        scopes = dap.response(dap.request("scopes", {"frameId": frame["id"]}))["body"]["scopes"]
        ref = next(s["variablesReference"] for s in scopes if s["name"] == "Locals")
        variables = dap.response(dap.request("variables", {"variablesReference": ref}))["body"]["variables"]
        local_names = {"offset"} if line == 5 else {"observed"} if "observed" in values else set()
        assert [(v["name"], v["value"]) for v in variables] == [(n, values[n]) for n in local_names], (frame, variables)
        for name in ("offset", "entryOnly", "aOnly", "bOnly", "observed"):
            watch = dap.response(dap.request("evaluate", {"expression": name, "frameId": frame["id"], "context": "watch"}))
            assert watch["success"] and watch["body"]["result"] == values.get(name, "not available"), (frame, name, watch)
    assert dap.response(dap.request("continue"))["success"]
    dap.wait(lambda m: m.get("event") == "terminated")
    assert any(m.get("event") == "output" and m["body"]["output"].strip() == "1509" for m in dap.history)
    dap.exit_cleanly()


def check_null_case_diagnostics(exe, root, lsp):
    # 같은 파일의 두 함수에서 콘솔과 언어 서버가 각각 라벨의 첫 토큰을 가리켜야 한다.
    message = "case label cannot be null"
    entry = root / "null_case.nc"
    uri = entry.as_uri()
    template = ('const string NoneText=null;\n'
                'int First(string s){switch(s){\n'
                '    case LABEL: return 1; default: return 0;}}\n'
                'int Second(string s){switch(s){\n'
                '        case "first",\n'
                '             LABEL: return 2; default: return 0;}}\n')
    for version, (label, rejected) in enumerate((
            ("null", True), ("NoneText", True), ('true ? NoneText : "ok"', True),
            ('(false ? "ok" : null)', True), ('false ? NoneText : "ok"', False)), 1):
        source = template.replace("LABEL", label)
        entry.write_text(source, encoding="utf-8")
        cli = subprocess.run([str(exe), "--check", str(entry), "--max-errors", "10"],
                             capture_output=True, text=True, encoding="utf-8", timeout=15)
        expected = [(3, 10, message), (6, 14, message)] if rejected else []
        assert cli.returncode == int(rejected), (label, cli.stderr)
        cli_errors = []
        for line in cli.stderr.splitlines():
            filename, row, column, detail = line.rsplit(":", 3)
            assert Path(filename).samefile(entry), line
            cli_errors.append((int(row), int(column), detail.strip()))
        assert cli_errors == expected, (label, cli.stderr)

        if version == 1:
            lsp.raw({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
                "textDocument": {"uri": uri, "text": source, "version": version}}})
        else:
            lsp.raw({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
                "textDocument": {"uri": uri, "version": version}, "contentChanges": [{"text": source}]}})
        diagnostics = lsp.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics"
                               and m["params"]["uri"] == uri)["params"]["diagnostics"]
        lsp_errors = [(d["range"]["start"]["line"] + 1, d["range"]["start"]["character"] + 1, d["message"])
                      for d in diagnostics]
        assert all(d["severity"] == 1 for d in diagnostics) and lsp_errors == expected, (label, diagnostics)


def check_module_search(root, start):
    # 모듈은 가져오는 파일 옆 또는 명시된 libPath 중 한 곳에서만 읽는다.
    entry = root / "lookup.nc"
    entry.write_text("import tasks;\nprint(tasks.Name());\n", encoding="utf-8")
    local = root / "tasks.nc"
    library = root / "Lib" / "tasks.nc"
    for module, text in ((local, "local"), (library, "library")):
        module.write_text(f'public string Name(){{\n return "{text}";\n}}\n', encoding="utf-8")

    for options, selected, output in (({}, local, "local"), ({"libPath": str(library.parent)}, library, "library")):
        dap = start()
        initialize(dap)
        reply = dap.response(dap.request("launch", {"program": str(entry), **options}))
        assert reply["success"], reply
        dap.wait(lambda m: m.get("event") == "initialized")
        for module in (local, library):
            reply = dap.response(dap.request("setBreakpoints", {
                "source": {"path": str(module)}, "breakpoints": [{"line": 2}]}))
            assert reply["body"]["breakpoints"][0]["verified"] == (module == selected), reply
        dap.response(dap.request("configurationDone"))
        dap.stop("breakpoint")
        frame = dap.response(dap.request("stackTrace"))["body"]["stackFrames"][0]
        assert Path(frame["source"]["path"]).resolve() == selected.resolve(), frame
        dap.response(dap.request("continue"))
        dap.wait(lambda m: m.get("event") == "terminated")
        assert output in [m["body"]["output"].strip() for m in dap.history if m.get("event") == "output"]
        dap.exit_cleanly()

    # 경로 한 곳에서 읽지 못하면 다른 유효한 모듈이 있어도 실행하지 않는다.
    sub = root / "no-modules"
    sub.mkdir()
    nested = sub / "entry.nc"
    nested.write_text(entry.read_text(encoding="utf-8"), encoding="utf-8")
    for script, options in ((nested, {}), (entry, {"libPath": str(sub)})):
        dap = start()
        initialize(dap)
        reply = dap.response(dap.request("launch", {"program": str(script), **options}))
        assert not reply["success"], reply
        assert any("module not found: tasks" in m["body"]["output"] for m in dap.history if m.get("event") == "output")
        dap.response(dap.request("disconnect"))
        dap.exit_cleanly()


def check_preserved_paths(root, start):
    folder = root / "ExactCase"
    folder.mkdir()
    entry = folder / "Main.nc"
    module = folder / "Counter.nc"
    module.write_text("public int Step(int n){\n return n+1;\n}\n", encoding="utf-8")
    entry.write_text("import Counter;\nprint(Counter.Step(1));\n", encoding="utf-8")
    dap = start("--dap", ["--preserve-path-case"])
    initialize(dap)
    launch(dap, entry, folder)
    # 편집기 URI와 모듈 경로가 드라이브 문자의 대소문자만 다르면 같은 모듈이다.
    client_path = str(module)
    if module.drive and module.drive.endswith(":"):
        client_path = client_path[0].lower() + client_path[1:]
    for path, expected in ((folder / "counter.nc", False), (client_path, True)):
        result = dap.response(dap.request("setBreakpoints", {
            "source": {"path": str(path)}, "breakpoints": [{"line": 2}]}))
        assert result["body"]["breakpoints"][0]["verified"] == expected, result
    dap.response(dap.request("configurationDone"))
    dap.stop("breakpoint")
    frames = dap.response(dap.request("stackTrace"))["body"]["stackFrames"]
    assert frames[0]["source"]["path"].replace("\\", "/").endswith("/ExactCase/Counter.nc"), frames
    assert frames[-1]["source"]["path"].replace("\\", "/").endswith("/ExactCase/Main.nc"), frames
    dap.response(dap.request("disconnect"))
    dap.exit_cleanly()


def check_module_case_identity(exe, root, start):
    # 실제 파일 시스템에서 두 표기가 같은 파일인지 확인한 뒤, 같은 소스를 세 도구에 준다.
    wallet = ('public struct Box { int value; };\n'
              'public int state=0;\npublic int Tick(){state++;return state;}\n'
              'print("wallet-init");\n')
    (root / "wallet.nc").write_text(wallet, encoding="utf-8")
    upper = root / "Wallet.nc"
    shared = upper.exists()
    if not shared:
        upper.write_text(wallet.replace("state=0", "state=40"), encoding="utf-8")
    imports = "import wallet as a;\nimport Wallet as b;\n"
    (root / "relay.nc").write_text(
        "import Wallet as b;\npublic int Tick(){return b.Tick();}\n", encoding="utf-8")
    state_output = ["wallet-init", "1", "2"] if shared else ["wallet-init", "wallet-init", "1", "41"]
    cases = [
        ("state", imports + 'print(a.Tick());\nprint(b.Tick());\n', state_output),
        ("transitive", 'import wallet as a;\nimport relay;\nprint(a.Tick());\nprint(relay.Tick());\n', state_output),
        ("type", imports + 'a.Box first=a.Box(17);\nb.Box second=first;\nprint(second.value);\n',
         ["wallet-init", "17"] if shared else None),
    ]
    for name, source, expected in cases:
        entry = root / ("case_" + name + ".nc")
        entry.write_text(source, encoding="utf-8")
        accepted = expected is not None
        mismatch = "cannot convert 'wallet.Box' to 'Wallet.Box'"

        cli = subprocess.run([str(exe), "--file", str(entry)], capture_output=True,
                             text=True, encoding="utf-8", timeout=15)
        if accepted:
            assert cli.returncode == 0 and cli.stdout.splitlines() == expected, (cli.stdout, cli.stderr)
        else:
            assert cli.returncode == 1 and mismatch in cli.stderr, cli.stderr

        lsp = start("--lsp")
        lsp.raw({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
        lsp.wait(lambda m: m.get("id") == 1)
        lsp.raw({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        lsp.raw({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
            "textDocument": {"uri": entry.as_uri(), "text": source, "version": 1}}})
        diagnostics = lsp.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics"
                               and m["params"]["uri"] == entry.as_uri())["params"]["diagnostics"]
        assert [d["message"] for d in diagnostics] == ([] if accepted else [mismatch]), diagnostics
        lsp.raw({"jsonrpc": "2.0", "id": 2, "method": "shutdown"})
        lsp.wait(lambda m: m.get("id") == 2)
        lsp.raw({"jsonrpc": "2.0", "method": "exit"})
        lsp.exit_cleanly()

        dap = start()
        initialize(dap)
        reply = dap.response(dap.request("launch", {"program": str(entry)}))
        assert reply["success"] == accepted, reply
        if accepted:
            dap.wait(lambda m: m.get("event") == "initialized")
            dap.response(dap.request("configurationDone"))
            finished = dap.wait(lambda m: m.get("event") in ("stopped", "terminated"))
            assert finished["event"] == "terminated", finished
            output = "".join(m["body"]["output"] for m in dap.history if m.get("event") == "output")
            assert [line for line in output.splitlines() if not line.startswith("[NeoCore]")] == expected, output
        else:
            assert any(mismatch in m["body"]["output"] for m in dap.history if m.get("event") == "output"), dap.history
            dap.response(dap.request("disconnect"))
        dap.exit_cleanly()


def check_debug_input_wait(dap, root, library, eof):
    script = root / "input_wait.nc"
    script.write_text("int n=0;\nwhile (n<30000) { n++; }\nprint(n);\n", encoding="utf-8")
    initialize(dap)
    reply = launch(dap, script, library, [{"line": 3}])
    assert reply["body"]["breakpoints"][0]["verified"], reply

    # 요청 하나와 다음 요청의 일부를 함께 보낸다. 나머지를 보내지 않아도 실행이 중단점에 닿아야 한다.
    configured = dap.request("configurationDone", flush=False)
    frame = dap.frame({"seq": 101, "type": "request", "command": "threads"})
    cut = 8 if eof else len(frame) - 1
    dap.process.stdin.write(frame[:cut])
    dap.process.stdin.flush()
    assert dap.response(configured)["success"]
    dap.stop("breakpoint")
    if eof:
        dap.process.stdin.close()
        dap.process.stdin = None
    else:
        # 정지 중에는 이전 요청의 남은 부분과 한꺼번에 도착한 다음 요청을 모두 처리한다.
        dap.process.stdin.write(frame[cut:])
        stack = dap.request("stackTrace")
        assert dap.response(101)["body"]["threads"]
        assert dap.response(stack)["body"]["stackFrames"][0]["line"] == 3
        assert dap.response(dap.request("disconnect"))["success"]
    dap.exit_cleanly()


def check_paused_worker_output(dap, root, library, disconnect):
    # 메인 스크립트가 멈춘 동안에도 워커가 계속 출력한다. 대기 시간 대신 실제 출력 이벤트에 맞춰 진행한다.
    (library / "reporter.nc").write_text(
        'import system;\n'
        'export void Report(array<float> data, array<float> f, array<int> i){\n'
        '  int n=0; float next=system.clock();\n'
        '  while(true){\n'
        '    if(system.clock()>=next){print("worker " .. n, " 한😀\\n"); n++; next=system.clock()+0.005;}\n'
        '  }\n'
        '}\n', encoding="utf-8")
    entry = root / "paused_output.nc"
    entry.write_text(
        'import jobs;\n'
        'JobPool pool=jobs.open("reporter", 1);\n'
        'pool.post("Report",array<float>(1));\n'
        'pool.close();\n'
        'print("resumed");\n', encoding="utf-8")
    initialize(dap)
    reply = launch(dap, entry, library, [{"line": 4}])
    assert reply["body"]["breakpoints"][0]["verified"], reply
    assert dap.response(dap.request("configurationDone"))["success"]
    dap.stop("breakpoint")

    def worker(message):
        return message.get("event") == "output" and message["body"]["output"].startswith("worker ")

    dap.wait(worker)
    assert dap.response(dap.request("threads"))["success"]
    dap.wait(worker)
    if disconnect:
        assert dap.response(dap.request("disconnect"))["success"]
    else:
        assert dap.response(dap.request("continue", {"threadId": 1}))["success"]
        dap.wait(lambda m: m.get("event") == "terminated")
        assert any(m.get("event") == "output" and m["body"]["output"] == "resumed\n" for m in dap.history)
    dap.exit_cleanly()
    lines = [m["body"]["output"] for m in dap.history if worker(m)]
    assert lines == [f"worker {i} 한😀\n" for i in range(len(lines))], lines
    seqs = [m["seq"] for m in dap.history]
    assert seqs == sorted(set(seqs)), seqs
    assert dap.messages.get(timeout=5) is None, "output after disconnect or termination"


def run_tests(exe):
    checks = 0
    with tempfile.TemporaryDirectory(prefix="neo-debug-") as directory:
        root = Path(directory)
        library = root / "Lib"
        library.mkdir()
        unicode_dir = root / "한글-😀"
        unicode_dir.mkdir()
        active = []

        def start(mode="--dap", extra=()):
            value = Session(exe, mode, root, extra)
            active.append(value)
            return value

        try:
            # 문자열 ID, 미지원 요청, UTF-16 열과 다중 행 시그니처.
            lsp = start("--lsp")
            lsp.raw({"jsonrpc": "2.0", "id": "문자-ID", "method": "initialize", "params": {}}, "content-length")
            assert lsp.wait(lambda m: m.get("id") == "문자-ID")["result"]["capabilities"]["positionEncoding"] == "utf-16"
            lsp.raw({"jsonrpc": "2.0", "id": "unknown", "method": "textDocument/unknownTestMethod", "params": {}})
            assert lsp.wait(lambda m: m.get("id") == "unknown")["error"]["code"] == -32601
            source = 'string s = "한글😀"; math.sq'
            uri = "file:///document.nc"
            lsp.raw({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
                "textDocument": {"uri": uri, "text": source}}})
            lsp.raw({"jsonrpc": "2.0", "id": 3, "method": "textDocument/completion", "params": {
                "textDocument": {"uri": uri}, "position": {"line": 0, "character": len(source.encode("utf-16-le")) // 2}}})
            items = lsp.wait(lambda m: m.get("id") == 3)["result"]["items"]
            assert any(item["label"] == "sqrt" for item in items), items
            source = 'math.pow(\n  [1, 2][0] + "a,b".len(), '
            lsp.raw({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
                "textDocument": {"uri": uri}, "contentChanges": [{"text": source}]}})
            lsp.raw({"jsonrpc": "2.0", "id": 4, "method": "textDocument/signatureHelp", "params": {
                "textDocument": {"uri": uri}, "position": {"line": 1, "character": len(source.splitlines()[1])}}})
            result = lsp.wait(lambda m: m.get("id") == 4)["result"]
            assert result and result["activeParameter"] == 1, result
            source = 'int Add(int a, float b) { return a; }\nAdd(1, '
            lsp.raw({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
                "textDocument": {"uri": uri}, "contentChanges": [{"text": source}]}})
            lsp.raw({"jsonrpc": "2.0", "id": 5, "method": "textDocument/signatureHelp", "params": {
                "textDocument": {"uri": uri}, "position": {"line": 1, "character": 7}}})
            result = lsp.wait(lambda m: m.get("id") == 5)["result"]
            assert result and "int Add(int a, float b)" in result["signatures"][0]["label"], result
            assert result["activeParameter"] == 1, result
            lsp.raw({"jsonrpc": "2.0", "id": 6, "method": "textDocument/hover", "params": {
                "textDocument": {"uri": uri}, "position": {"line": 1, "character": 1}}})
            assert "int Add" in lsp.wait(lambda m: m.get("id") == 6)["result"]["contents"]["value"]
            cr_source = '// leading comment\rint Add(int a, int b){return a+b;}\rAdd(1, '
            lsp.raw({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
                "textDocument": {"uri": uri}, "contentChanges": [{"text": cr_source}]}})
            lsp.raw({"jsonrpc": "2.0", "id": "cr-signature", "method": "textDocument/signatureHelp", "params": {
                "textDocument": {"uri": uri}, "position": {"line": 2, "character": 7}}})
            result = lsp.wait(lambda m: m.get("id") == "cr-signature")["result"]
            assert result and result["activeParameter"] == 1, result
            assert "int Add(int a, int b)" in result["signatures"][0]["label"], result
            source = 'import system; system.json'
            lsp.raw({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
                "textDocument": {"uri": uri}, "contentChanges": [{"text": source}]}})
            lsp.raw({"jsonrpc": "2.0", "id": "json-complete", "method": "textDocument/completion", "params": {
                "textDocument": {"uri": uri}, "position": {"line": 0, "character": len(source)}}})
            items = lsp.wait(lambda m: m.get("id") == "json-complete")["result"]["items"]
            assert {"jsonEncode", "jsonDecode"}.issubset({item["label"] for item in items}), items
            for request_id, source, parameter, signature in (
                ("json-generic", 'import system; system.jsonDecode<map<string,list<int>>>(', 0, "T system.jsonDecode<T>(string text)"),
                ("json-outer", 'import system; system.jsonEncode(system.jsonDecode<map<string,list<int>>>("{}"), ', 1, "string system.jsonEncode("),
            ):
                lsp.raw({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
                    "textDocument": {"uri": uri}, "contentChanges": [{"text": source}]}})
                lsp.raw({"jsonrpc": "2.0", "id": request_id, "method": "textDocument/signatureHelp", "params": {
                    "textDocument": {"uri": uri}, "position": {"line": 0, "character": len(source)}}})
                result = lsp.wait(lambda m: m.get("id") == request_id)["result"]
                assert result and result["activeParameter"] == parameter, result
                assert signature in result["signatures"][0]["label"], result
            bad_line = 'string text="한글😀"; int wrong="bad";'
            for separator in ('\n', '\r\n', '\r'):
                source = '// comment' + separator + bad_line
                lsp.raw({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
                    "textDocument": {"uri": uri}, "contentChanges": [{"text": source}]}})
                diagnostic = lsp.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics"
                                      and m.get("params", {}).get("diagnostics"))["params"]["diagnostics"][0]
                assert diagnostic["source"] == "NeoCore", diagnostic
                assert diagnostic["range"]["start"]["line"] == 1, diagnostic
                assert diagnostic["range"]["start"]["character"] == len(bad_line[:bad_line.index('"bad"')].encode("utf-16-le")) // 2, diagnostic
            source = 'int value=1;'
            lsp.raw({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
                "textDocument": {"uri": uri}, "contentChanges": [{"text": source}]}})
            cleared = lsp.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics"
                               and m.get("params", {}).get("uri") == uri and m["params"].get("diagnostics") == [])
            assert cleared
            check_null_case_diagnostics(exe, root, lsp)
            checks += 5
            lsp.raw({"jsonrpc": "2.0", "id": "shutdown", "method": "shutdown"})
            lsp.wait(lambda m: m.get("id") == "shutdown")
            lsp.raw({"jsonrpc": "2.0", "method": "exit"})
            lsp.exit_cleanly()
            checks += 14

            # 열린 모듈의 저장 전 변경을 모든 가져오기 루트에 반영하며 진단을 합친다.
            overlay_dir = root / "Buffers"
            overlay_dir.mkdir()
            overlay = overlay_dir / "wallet.nc"
            overlay.write_text("public int Value(){return 1;}\n", encoding="utf-8")
            mixed_case = (overlay_dir / "Wallet.nc").exists()
            module_name = "Wallet" if mixed_case else "wallet"
            overlay_uri = (overlay_dir / ("wAlLeT.nc" if mixed_case else "wallet.nc")).as_uri()
            parent_uris = [(overlay_dir / ("Parent" + str(i) + ".nc")).as_uri() for i in range(2)]
            lsp = start("--lsp")
            lsp.raw({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
            lsp.wait(lambda m: m.get("id") == 1)
            # 조회는 예약된 컴파일보다 앞서므로 자동완성 응답을 진단 완료 신호로 쓰지 않는다.
            def published_after_edits(targets, overlay_version=None):
                published = {}
                while not all(uri in published for uri in targets):
                    params = lsp.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics")["params"]
                    if params["uri"] == overlay_uri and params.get("version") != overlay_version:
                        continue
                    published[params["uri"]] = [d["message"] for d in params["diagnostics"]]
                return published

            for parent_uri in parent_uris:
                lsp.raw({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
                    "textDocument": {"uri": parent_uri, "text": f"import {module_name} as w; int value=w.Value();"}}})
            assert not any(published_after_edits(parent_uris).values())
            lsp.raw({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
                "textDocument": {"uri": overlay_uri, "text": "public int Value(){return missing;}"}}})
            published = published_after_edits(parent_uris + [overlay_uri], 0)
            assert {u for u, errors in published.items() if errors} == {overlay_uri}, published
            assert "missing" in published[overlay_uri][0], published
            lsp.raw({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
                "textDocument": {"uri": overlay_uri}, "contentChanges": [{"text": 'public string Value(){return "edited";}'}]}})
            published = published_after_edits(parent_uris + [overlay_uri], 1)
            assert published[overlay_uri] == [], published
            assert {u for u, errors in published.items() if errors} == set(parent_uris), published
            assert all("cannot convert" in published[u][0] for u in parent_uris), published
            lsp.raw({"jsonrpc": "2.0", "method": "textDocument/didClose", "params": {"textDocument": {"uri": overlay_uri}}})
            published = published_after_edits(parent_uris)
            assert all(published[u] == [] for u in parent_uris), published
            lsp.raw({"jsonrpc": "2.0", "id": "shutdown", "method": "shutdown"})
            lsp.wait(lambda m: m.get("id") == "shutdown")
            lsp.raw({"jsonrpc": "2.0", "method": "exit"})
            lsp.exit_cleanly()
            checks += 4

            # 소문자 헤더와 잘못된 JSON을 처리하고 다음 정상 요청도 계속 받는다.
            dap = start()
            assert dap.response(dap.request("initialize", header_name="content-length"))["success"]
            dap.raw('{"seq":999,"type":"request","command":"threads",')
            malformed = dap.response(0)
            assert not malformed["success"] and malformed.get("message"), malformed
            assert dap.response(dap.request("initialize"))["success"]
            dap.response(dap.request("disconnect"))
            dap.exit_cleanly()
            checks += 3

            # 상한보다 큰 길이는 본문이나 EOF를 기다리지 않고 종료해야 한다.
            for mode in ("--dap", "--lsp"):
                oversized = start(mode)
                oversized.process.stdin.write(b"Content-Length: 8388609\r\n\r\n")
                oversized.process.stdin.flush()
                oversized.exit_cleanly()
                checks += 1

            # 중단점 응답 개수, 한글 파일 경로, 순환 변수, 반복 hover의 참조 안정성.
            script = unicode_dir / "main.nc"
            script.write_text('int seq = 42;\nlist<fn()->void> a = [];\na.append(fn()->void { print(a.len()); });\nprint(seq);\n', encoding="utf-8")
            dap = start()
            initialize(dap)
            reply = launch(dap, script, library, [
                {"line": 0}, {"line": -1}, {"line": 4, "logMessage": "unsupported"}, {"line": 4}])
            states = reply["body"]["breakpoints"]
            assert len(states) == 4 and [x["verified"] for x in states] == [False, False, False, True], states
            assert not dap.response(dap.request("continue"))["success"]
            dap.response(dap.request("configurationDone"))
            dap.stop("breakpoint")
            value = dap.response(dap.request("evaluate", {"expression": "seq", "frameId": 0}))
            assert value["body"]["result"] == "42", value
            assert not dap.response(dap.request("scopes", {"frameId": 2147483647}))["success"]
            checks += 1
            refs = []
            for _ in range(20):
                value = dap.response(dap.request("evaluate", {"expression": "a", "frameId": 0}))
                refs.append(value["body"]["variablesReference"])
            assert refs[0] and len(set(refs)) == 1, refs
            children = dap.response(dap.request("variables", {"variablesReference": refs[0]}))
            assert len(children["body"]["variables"]) == 1
            assert children["body"]["variables"][0]["variablesReference"] == 0
            unknown = dap.response(dap.request('unknown"command'))
            assert not unknown["success"] and unknown["command"] == 'unknown"command'
            dap.response(dap.request("disconnect"))
            dap.exit_cleanly()
            checks += 6

            # 모듈의 원본 줄과 정적 지역 이름을 유지하고 구조체 필드를 이름으로 표시한다.
            module = library / "support.nc"
            module.write_text("public int Sum(int n) {\n int value=n+1;\n return value;\n}\n", encoding="utf-8")
            module_main = root / "module-main.nc"
            module_main.write_text("import support;\nint result=support.Sum(4);\nprint(result);\n", encoding="utf-8")
            dap = start()
            initialize(dap)
            launch(dap, module_main, library)
            reply = dap.response(dap.request("setBreakpoints", {
                "source": {"path": str(module)}, "breakpoints": [{"line": 3}]}))
            assert reply["body"]["breakpoints"][0]["verified"], reply
            dap.response(dap.request("configurationDone"))
            dap.stop("breakpoint")
            frames = dap.response(dap.request("stackTrace"))["body"]["stackFrames"]
            assert frames[0]["line"] == 3 and frames[0]["name"] == "Sum", frames
            assert Path(frames[0]["source"]["path"]).resolve() == module.resolve(), frames
            value = dap.response(dap.request("evaluate", {"expression": "value", "frameId": 0}))
            assert value["body"]["result"] == "5" and value["body"]["type"] == "int", value
            dap.response(dap.request("disconnect"))
            dap.exit_cleanly()
            checks += 3

            check_module_search(root, start)
            checks += 2
            check_module_case_identity(exe, root, start)
            checks += 9
            check_preserved_paths(root, start)
            checks += 1

            structure = root / "struct.nc"
            structure.write_text("struct Point { float x; float y; };\nPoint point=Point(1.0,2.0);\nint stop=1;\nprint(stop);\n", encoding="utf-8")
            dap = start()
            initialize(dap)
            # 상수 선언은 디버거를 붙이기 전에 끝난다. 실행문에서 이미 준비된 값과 구조체를 본다.
            reply = launch(dap, structure, library, [{"line": 3}, {"line": 4}])
            assert [bp["verified"] for bp in reply["body"]["breakpoints"]] == [False, True], reply
            dap.response(dap.request("configurationDone"))
            dap.stop("breakpoint")
            prepared = dap.response(dap.request("evaluate", {"expression": "stop", "frameId": 0}))
            assert prepared["body"]["result"] == "1", prepared
            value = dap.response(dap.request("evaluate", {"expression": "point", "frameId": 0}))
            assert value["body"]["type"] == "Point", value
            fields = dap.response(dap.request("variables", {"variablesReference": value["body"]["variablesReference"]}))["body"]["variables"]
            assert [field["name"] for field in fields] == ["x", "y"], fields
            assert all(field["type"] == "float" for field in fields), fields
            dap.response(dap.request("disconnect"))
            dap.exit_cleanly()
            checks += 2

            # 64개 원소가 자기 목록을 가리켜도 hover와 자식 응답은 작은 유한 크기다.
            cyclic = root / "wide-cycle.nc"
            cyclic.write_text("list<fn()->void> wide=[];\n"
                              "for(int i in 0,64) wide.append(fn()->void { print(wide.len()); });\nprint(1);\n", encoding="utf-8")
            dap = start()
            initialize(dap)
            reply = launch(dap, cyclic, library, [{"line": 3}])
            assert reply["body"]["breakpoints"][0]["verified"], reply
            dap.response(dap.request("configurationDone"))
            dap.stop("breakpoint")
            hover = dap.response(dap.request("evaluate", {"expression": "wide", "frameId": 0}))
            reference = hover["body"]["variablesReference"]
            assert hover["success"] and reference and len(json.dumps(hover).encode()) < 4096, hover
            values = dap.response(dap.request("variables", {"variablesReference": reference}))
            assert len(values["body"]["variables"]) == 64 and len(json.dumps(values).encode()) < 32768, values
            assert all(value["variablesReference"] == 0 for value in values["body"]["variables"]), values
            again = dap.response(dap.request("evaluate", {"expression": "wide", "frameId": 0}))
            assert again["body"]["variablesReference"] == reference
            dap.response(dap.request("disconnect"))
            dap.exit_cleanly()
            checks += 3

            # 깊은 중첩은 컴파일 실패로 응답하며 이전 파일의 중단점 정보도 지운다.
            deep = root / "deep.nc"
            deep.write_text("int value=" + "(" * 256 + "0" + ")" * 256 + ";\n", encoding="utf-8")
            dap = start()
            initialize(dap)
            reply = launch(dap, script, library, [{"line": 4}])
            assert reply["body"]["breakpoints"][0]["verified"], reply
            failed = dap.response(dap.request("launch", {"program": str(deep), "libPath": str(library)}))
            assert not failed["success"], failed
            for path, line in ((deep, 1), (script, 4)):
                reply = dap.response(dap.request("setBreakpoints", {
                    "source": {"path": str(path)}, "breakpoints": [{"line": line}, {"line": 10000}]}))
                states = reply["body"]["breakpoints"]
                assert len(states) == 2 and all(not state["verified"] for state in states), reply
            assert dap.response(dap.request("threads"))["success"]
            dap.response(dap.request("disconnect"))
            dap.exit_cleanly()
            checks += 2

            # DAP 컴파일 진단의 열도 UTF-8 바이트가 아닌 UTF-16 문자 단위다.
            bad_unicode = unicode_dir / "invalid.nc"
            bad_source = 'string text="😀"; int value=missing;\n'
            bad_unicode.write_text(bad_source, encoding="utf-8")
            dap = start()
            initialize(dap)
            failed = dap.response(dap.request("launch", {"program": str(bad_unicode)}))
            assert not failed["success"], failed
            diagnostic = next(m["body"] for m in dap.history if m.get("event") == "neoCoreCompileError")
            expected_column = len(bad_source[:bad_source.index("missing")].encode("utf-16-le")) // 2 + 1
            assert diagnostic["line"] == 1 and diagnostic["column"] == expected_column, diagnostic
            dap.response(dap.request("disconnect"))
            dap.exit_cleanly()
            checks += 1

            # 잘못된 날짜 형식은 어댑터 종료 대신 검사 가능한 실행 오류로 남는다.
            bad_date = root / "bad-date.nc"
            bad_date.write_text('import system;\nstring value=system.utc_date("%Q",0);\n', encoding="utf-8")
            dap = start()
            initialize(dap)
            launch(dap, bad_date, library)
            dap.response(dap.request("configurationDone"))
            dap.stop("exception")
            description = dap.response(dap.request("exceptionInfo"))["body"]["description"]
            assert "system.utc_date" in description and "format" in description, description
            assert dap.response(dap.request("threads"))["success"]
            dap.response(dap.request("disconnect"))
            dap.exit_cleanly()
            checks += 2

            long_key = root / "long-key.nc"
            key = "\ud55c\U0001f600" * 700
            long_key.write_text("import system;\nmap<string,int> data=system.jsonDecode<map<string,int>>("
                                + json.dumps(json.dumps({key: False}, ensure_ascii=False), ensure_ascii=False)
                                + ");\n", encoding="utf-8")
            cli = subprocess.run([str(exe), "--debug", "--file", str(long_key)], capture_output=True, timeout=10)
            assert cli.returncode == 1 and len(cli.stderr) <= 1023, cli.stderr
            assert "...: expected int : IP(" in cli.stderr.decode("utf-8"), cli.stderr
            dap = start()
            initialize(dap)
            launch(dap, long_key, library)
            dap.response(dap.request("configurationDone"))
            dap.stop("exception")
            output = next(m["body"]["output"] for m in dap.history if m.get("event") == "output"
                          and m["body"].get("category") == "stderr" and "expected int" in m["body"]["output"])
            assert len(output.encode("utf-8")) <= 1023, output
            description = dap.response(dap.request("exceptionInfo"))["body"]["description"]
            assert len(description.encode("utf-8")) <= 1023 and "...: expected int" in description, description
            assert key.startswith(description.split("...:", 1)[0].split("$.", 1)[1]), description
            dap.response(dap.request("disconnect"))
            dap.exit_cleanly()
            checks += 5

            check_variable_type_capability(start, root, library)
            check_legacy_breakpoints(start(), root, library)
            check_lsp_lifecycle(start)
            check_windows_script_suffixes(start, root, library)
            check_dap_file_uris(start(), root, library)
            check_aliased_breakpoints(start(), root)
            check_local_file_uris(start, root)
            check_zero_based_dap(start(), root, library)
            for check in (check_add_running_breakpoint, check_clear_running_breakpoints,
                          check_concat_lines, check_quaternion_components, check_boxed_capture_depth,
                          check_vector_capture_budget,
                          check_step_out_on_caller_line, check_lambda_end, check_lambda_factory,
                          check_switch_lines, check_switch_effect, check_switch_fault,
                          check_captured_values, check_collection_values, check_shallow_aliases,
                          check_partially_expanded_aliases, check_snapshot_names, check_capture_budget,
                          check_requested_globals, check_snapshot_roots, check_snapshot_lists, check_snapshot_spare,
                          check_struct_snapshot, check_struct_text, check_struct_shares,
                          check_nested_inventory, check_snapshot_redistribution, check_redistributed_alias,
                          check_snapshot_exact, check_snapshot_overflow,
                          check_map_snapshot_limit, check_map_key_budget, check_long_function_name,
                          check_nan_display, check_stack_pages):
                check(start(), root, library)
                checks += 1
            check_nested_inventory(start(), root, library, small_frame=True)
            checks += 1
            check_unknown_dap_line(start(), root, library)
            check_null_display(start(), root, library)
            check_omitted_children(start(), root, library)
            check_module_frame_globals(start(), root, library)
            checks += 5
            check_local_block_scopes(start(), root / "block-scopes.nc", library)
            checks += 3

            # 한 단계 건너뛰기 중 자식 함수 중단점도 지키며, 호출자 프레임에 전역을 표시한다.
            calls = root / "stepping.nc"
            calls.write_text(
                "int shared=42;\n"
                "int shadow=1;\n"
                "int Callee() {\n"
                " int inside=7;\n"
                " return inside+1;\n"
                "}\n"
                "int Caller() {\n"
                " int shadow=99;\n"
                " int result=Callee();\n"
                " return result+shadow;\n"
                "}\n"
                "int answer=Caller();\n"
                "print(answer);\n", encoding="utf-8")
            dap = start()
            initialize(dap)
            reply = launch(dap, calls, library, [{"line": 9}, {"line": 4}])
            assert all(bp["verified"] for bp in reply["body"]["breakpoints"]), reply
            dap.response(dap.request("configurationDone"))
            dap.stop("breakpoint")
            frames = dap.response(dap.request("stackTrace"))["body"]["stackFrames"]
            assert frames[0]["line"] == 9 and "Caller" in frames[0]["name"], frames
            assert dap.response(dap.request("next"))["success"]
            dap.stop("breakpoint")
            frames = dap.response(dap.request("stackTrace"))["body"]["stackFrames"]
            assert frames[0]["line"] == 4 and "Callee" in frames[0]["name"], frames
            caller = next(frame for frame in frames if "Caller" in frame["name"])
            assert caller["id"] != frames[0]["id"], frames
            for expression, expected in (("shared", "42"), ("shadow", "99")):
                value = dap.response(dap.request("evaluate", {
                    "expression": expression, "frameId": caller["id"]}))
                assert value["success"] and value["body"]["result"] == expected, value
            variables = dap.response(dap.request("variables", {
                "variablesReference": 1000 + caller["id"]}))["body"]["variables"]
            assert all(v["name"] != "shared" for v in variables), variables
            assert dap.response(dap.request("continue"))["success"]
            finished = dap.wait(lambda m: m.get("event") in ("stopped", "terminated"))
            assert finished["event"] == "terminated", finished
            dap.exit_cleanly()
            checks += 6

            # 같은 호출 줄은 복귀 직후 다시 멈추지 않고, 다음 반복에서는 한 번씩 멈춘다.
            repeated = root / "repeated-call.nc"
            repeated.write_text(
                "int total=0;\n"
                "void Add(int n) {\n"
                " total+=n;\n"
                "}\n"
                "for (int i in 0, 3) {\n"
                " Add(i);\n"
                "}\n"
                "print(total);\n", encoding="utf-8")
            dap = start()
            initialize(dap)
            reply = launch(dap, repeated, library, [{"line": 6}])
            assert reply["body"]["breakpoints"][0]["verified"], reply
            dap.response(dap.request("configurationDone"))
            for expected in range(3):
                dap.stop("breakpoint")
                frames = dap.response(dap.request("stackTrace"))["body"]["stackFrames"]
                assert frames[0]["line"] == 6, frames
                value = dap.response(dap.request("evaluate", {"expression": "i", "frameId": frames[0]["id"]}))
                assert value["success"] and value["body"]["result"] == str(expected), value
                assert dap.response(dap.request("continue"))["success"]
                checks += 1
            finished = dap.wait(lambda m: m.get("event") in ("stopped", "terminated"))
            assert finished["event"] == "terminated", finished
            stops = [m for m in dap.history if m.get("event") == "stopped"]
            assert len(stops) == 3, stops
            dap.exit_cleanly()
            checks += 1

            # 코루틴의 yield와 종료 모두 호출자 문장으로 돌아와야 한다.
            coroutine = root / "coroutine-step.nc"
            coroutine.write_text(
                "import coroutine;\n"
                "int progress=0;\n"
                "void Work() {\n"
                " progress+=1;\n"
                " yield;\n"
                " progress+=10;\n"
                "}\n"
                "coroutine<fn()->void> co=coroutine.create(Work);\n"
                "coroutine.resume(co);\n"
                "int afterFirst=progress;\n"
                "coroutine.resume(co);\n"
                "int afterSecond=progress;\n"
                "print(afterFirst+afterSecond);\n", encoding="utf-8")
            for command, break_lines in (("next", (9, 11)), ("stepOut", (4, 6))):
                dap = start()
                initialize(dap)
                reply = launch(dap, coroutine, library, [{"line": line} for line in break_lines])
                assert all(bp["verified"] for bp in reply["body"]["breakpoints"]), reply
                dap.response(dap.request("configurationDone"))
                for break_line, target_line, progress in zip(break_lines, (10, 12), (1, 11)):
                    dap.stop("breakpoint")
                    frames = dap.response(dap.request("stackTrace"))["body"]["stackFrames"]
                    assert frames[0]["line"] == break_line, (command, frames)
                    assert dap.response(dap.request(command))["success"]
                    dap.stop("step")
                    frames = dap.response(dap.request("stackTrace"))["body"]["stackFrames"]
                    assert frames[0]["line"] == target_line and "Work" not in frames[0]["name"], (command, frames)
                    value = dap.response(dap.request("evaluate", {"expression": "progress", "frameId": frames[0]["id"]}))
                    assert value["success"] and value["body"]["result"] == str(progress), (command, value)
                    assert dap.response(dap.request("continue"))["success"]
                    checks += 2
                finished = dap.wait(lambda m: m.get("event") in ("stopped", "terminated"))
                assert finished["event"] == "terminated", (command, finished)
                dap.exit_cleanly()

            # 코루틴 안에서 누른 next는 yield 뒤 같은 코루틴을 기다리다가 종료 시 재개자로 넘어간다.
            dap = start()
            initialize(dap)
            reply = launch(dap, coroutine, library, [{"line": 5}])
            assert reply["body"]["breakpoints"][0]["verified"], reply
            dap.response(dap.request("configurationDone"))
            dap.stop("breakpoint")
            for line in (6, 7, 12):
                assert dap.response(dap.request("next"))["success"]
                dap.stop("step")
                frame = dap.response(dap.request("stackTrace"))["body"]["stackFrames"][0]
                assert frame["line"] == line and ("Work" in frame["name"]) == (line != 12), frame
                checks += 1
            assert dap.response(dap.request("continue"))["success"]
            assert dap.wait(lambda m: m.get("event") in ("stopped", "terminated"))["event"] == "terminated"
            dap.exit_cleanly()

            # 중첩 함수의 yield는 stepOut 완료가 아니며 실제 반환 뒤 부모 문장에서 멈춘다.
            nested_coroutine = root / "nested-coroutine-step.nc"
            nested_coroutine.write_text(
                "import coroutine;\n"
                "int progress=0;\n"
                "void Inner() {\n"
                " progress+=1;\n"
                " yield;\n"
                " progress+=10;\n"
                " return;\n"
                "}\n"
                "void Work() {\n"
                " Inner();\n"
                " progress+=100;\n"
                "}\n"
                "coroutine<fn()->void> co=coroutine.create(Work);\n"
                "coroutine.resume(co);\n"
                "int afterFirst=progress;\n"
                "coroutine.resume(co);\n"
                "int afterSecond=progress;\n"
                "print(afterSecond);\n", encoding="utf-8")
            dap = start()
            initialize(dap)
            reply = launch(dap, nested_coroutine, library, [{"line": 4}])
            assert reply["body"]["breakpoints"][0]["verified"], reply
            dap.response(dap.request("configurationDone"))
            dap.stop("breakpoint")
            frames = dap.response(dap.request("stackTrace"))["body"]["stackFrames"]
            assert frames[0]["line"] == 4 and "Inner" in frames[0]["name"], frames
            assert dap.response(dap.request("stepOut"))["success"]
            dap.stop("step")
            frames = dap.response(dap.request("stackTrace"))["body"]["stackFrames"]
            assert frames[0]["line"] == 11 and "Work" in frames[0]["name"], frames
            value = dap.response(dap.request("evaluate", {"expression": "progress", "frameId": frames[0]["id"]}))
            assert value["success"] and value["body"]["result"] == "11", value
            assert dap.response(dap.request("continue"))["success"]
            finished = dap.wait(lambda m: m.get("event") in ("stopped", "terminated"))
            assert finished["event"] == "terminated", finished
            dap.exit_cleanly()
            checks += 2

            # 중첩 호출에서 멈춘 코루틴을 버리면 뒤의 코루틴은 명시한 중단점에서만 멈춘다.
            dropped = root / "dropped-coroutine.nc"
            dropped.write_text(
                "import coroutine;\n"
                "void Nested(){\n yield;\n}\n"
                "void A(){Nested();}\n"
                "void B(){\n print(42);\n}\n"
                "void Run(fn()->void task){\n"
                " coroutine<fn()->void> c=coroutine.create(task);\n"
                " coroutine.resume(c);\n"
                "}\nRun(A);\nRun(B);\n", encoding="utf-8")
            for lines in ((3,), (3, 7)):
                dap = start()
                initialize(dap)
                reply = launch(dap, dropped, library, [{"line": line} for line in lines])
                assert all(bp["verified"] for bp in reply["body"]["breakpoints"]), reply
                dap.response(dap.request("configurationDone"))
                dap.stop("breakpoint")
                assert dap.response(dap.request("stepOut"))["success"]
                if 7 in lines:
                    dap.stop("breakpoint")
                    frame = dap.response(dap.request("stackTrace"))["body"]["stackFrames"][0]
                    assert frame["name"] == "B" and frame["line"] == 7, frame
                    assert dap.response(dap.request("continue"))["success"]
                finished = dap.wait(lambda m: m.get("event") in ("stopped", "terminated"))
                assert finished["event"] == "terminated", finished
                dap.exit_cleanly()
                checks += 1

            # Step Out 요청 뒤 부모를 닫으면 자식이 실제 복귀한 함수에서 멈춘다.
            closed = root / "closed-resumer.nc"
            closed.write_text(
                "import coroutine;\n"
                "coroutine<fn()->void> parent=null;\n"
                "void Child(){\n coroutine.close(parent);\n yield;\n}\n"
                "coroutine<fn()->void> child=coroutine.create(Child);\n"
                "void Parent(){coroutine.resume(child);}\n"
                "void Caller(){\n coroutine.resume(parent);\n print(1);\n}\n"
                "parent=coroutine.create(Parent);\nCaller();\nprint(2);\n", encoding="utf-8")
            # 자식이 부모를 닫기 전에 부모의 resume 줄에서 요청한 단계 실행도 Caller로 이어진다.
            for origin, command in ((4, "stepOut"), (8, "stepOut"), (8, "next")):
                dap = start()
                initialize(dap)
                reply = launch(dap, closed, library, [{"line": origin}])
                assert reply["body"]["breakpoints"][0]["verified"], reply
                dap.response(dap.request("configurationDone"))
                dap.stop("breakpoint")
                for step, name, line in ((command, "Caller", 11), ("stepOut", "##_global", 15)):
                    assert dap.response(dap.request(step))["success"]
                    dap.stop("step")
                    frame = dap.response(dap.request("stackTrace"))["body"]["stackFrames"][0]
                    assert (frame["name"], frame["line"]) == (name, line), frame
                    checks += 1
                assert dap.response(dap.request("continue"))["success"]
                finished = dap.wait(lambda m: m.get("event") in ("stopped", "terminated"))
                assert finished["event"] == "terminated", finished
                dap.exit_cleanly()

            # 중단점 직후와 자동 슬라이스 뒤에도 일반 실행처럼 동기 내장 함수를 쓸 수 있다.
            sliced = root / "sliced-native.nc"
            sliced.write_text(
                "list<int> values=[3,1,2];\n"
                "values.sort(fn(int a,int b)->bool {return a<b;});\n"
                "int count=0;\n"
                "for(int i in 0,12000){count+=1;}\n"
                "map<int,int> scores={1:4,2:2};\n"
                "scores.sort(fn(int a,int b)->bool {return a<b;});\n"
                'if(count==12000 && values[0]==1 && scores.values()[0]==2 && "item42".regex_match("[a-z]+[0-9]+"))\n'
                ' print("native-slice-ok");\n', encoding="utf-8")
            for no_debug in (False, True):
                dap = start()
                initialize(dap)
                if no_debug:
                    reply = dap.response(dap.request("launch", {"program": str(sliced), "noDebug": True}))
                    assert reply["success"], reply
                else:
                    reply = launch(dap, sliced, library, [{"line": 1}])
                    assert reply["body"]["breakpoints"][0]["verified"], reply
                    dap.response(dap.request("configurationDone"))
                    dap.stop("breakpoint")
                    assert dap.response(dap.request("continue"))["success"]
                finished = dap.wait(lambda m: m.get("event") in ("stopped", "terminated"))
                assert finished["event"] == "terminated", finished
                output = "".join(m["body"]["output"] for m in dap.history if m.get("event") == "output")
                assert "native-slice-ok" in output, output
                dap.exit_cleanly()
                checks += 1

            for eof in (False, True):
                check_debug_input_wait(start(), root, library, eof)
                checks += 1

            # 실행 중 pause와 disconnect, 입력 EOF가 같은 스레드의 슬라이스 사이에서 처리된다.
            loop = root / "loop.nc"
            loop.write_text("int count=0;\nwhile (true) { count++; }\n", encoding="utf-8")
            for eof in (False, True):
                dap = start()
                initialize(dap)
                launch(dap, loop, library)
                dap.response(dap.request("configurationDone"))
                if eof:
                    dap.process.stdin.close()
                    dap.process.stdin = None
                else:
                    assert dap.response(dap.request("threads"))["success"]
                    assert dap.response(dap.request("pause"))["success"]
                    dap.stop("pause")
                    dap.response(dap.request("disconnect"))
                dap.exit_cleanly()
                checks += 1

            # 오류 정리 이후에도 제한된 스택·지역값 스냅샷을 읽을 수 있다.
            fault = root / "fault.nc"
            fault.write_text("int Boom() {\n int keep=77;\n int zero=0; return keep / zero;\n}\nBoom();\n", encoding="utf-8")
            dap = start()
            initialize(dap)
            launch(dap, fault, library)
            dap.response(dap.request("configurationDone"))
            dap.stop("exception")
            frames = dap.response(dap.request("stackTrace"))["body"]["stackFrames"]
            assert frames and "Boom" in frames[0]["name"], frames
            variables = dap.response(dap.request("variables", {"variablesReference": 1000}))["body"]["variables"]
            assert any(v["name"] == "keep" and v["value"] == "77" for v in variables), variables
            assert dap.response(dap.request("exceptionInfo"))["body"]["description"]
            dap.response(dap.request("disconnect"))
            dap.exit_cleanly()
            checks += 3

            # 동기 정렬 콜백이 실패해도 비교 함수와 호출자의 정리 전 프레임을 조회할 수 있다.
            for kind, element_type, declaration, values in (
                    ("list", "int", "list<int> items=[7,2];", ("7", "2")),
                    ("map", "string", 'map<int,string> items={1:"seven",2:"two"};', ("seven", "two"))):
                check_sort_fault(start(), root / (kind + "_sort.nc"), library, element_type, declaration, values)
                checks += 1

            for disconnect in (False, True):
                check_paused_worker_output(start(), root, library, disconnect)
                checks += 1

            # 출력 바이트 경계가 UTF-8을 자르지 않고, 출력 이벤트가 다음 정지보다 먼저 온다.
            output = root / "output.nc"
            text = "가😀" * 3121
            output.write_text('string part="' + text + '";\nprint(part..part..part,"");\nprint("stop");\n', encoding="utf-8")
            dap = start()
            initialize(dap)
            launch(dap, output, library, [{"line": 3}])
            dap.response(dap.request("configurationDone"))
            dap.stop("breakpoint")
            rendered = "".join(m.get("body", {}).get("output", "") for m in dap.history if m.get("event") == "output")
            assert rendered.endswith(text * 3) and "\ufffd" not in rendered, len(rendered)
            seqs = [m["seq"] for m in dap.history]
            assert seqs == sorted(set(seqs)), seqs
            dap.response(dap.request("disconnect"))
            dap.exit_cleanly()
            checks += 2
        finally:
            for session in active:
                session.close()
    print(f"debug_adapter_regression: {checks} checks, 0 failures")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("console", type=Path)
    run_tests(parser.parse_args().console.resolve())
