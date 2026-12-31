import json
import os
import pathlib
import stat
import subprocess
import sys
import tempfile
import time

from debug_adapter_regression import Session, children, evaluate, initialize


console = pathlib.Path(sys.argv[1]).resolve()
exporter = pathlib.Path(sys.argv[2]).resolve()
checks = 0


def require(condition, label):
    global checks
    checks += 1
    if not condition:
        raise AssertionError(label)


def run(*arguments):
    return subprocess.run([str(console), *map(str, arguments)], text=True, encoding="utf-8", errors="replace", capture_output=True, timeout=20)


def check_jit(root):
    script = root / "jit.nc"
    script.write_text("int Twice(int n) { return n*2; }\nprint(Twice(21));\n", encoding="utf-8")
    for flags in ((), ("--jit", "off")):
        result = run(*flags, "--stats", "--file", script)
        require(result.returncode == 0 and "42" in result.stdout.splitlines()
                and "JIT off compiled=0 native_calls=0 code_bytes=0" in result.stdout, "JIT default/off")
    result = run("--file", script, "--jit", "invalid")
    require(result.returncode == 2 and "--jit expects on or off" in result.stderr, "JIT invalid option")
    result = run("--file", script, "--jit", "on", "--stats")
    if os.getenv("NEOCORE_TEST_C1") == "0" or ("NEOCORE_TEST_C1" not in os.environ and result.returncode == 2):
        require(result.returncode == 2 and "does not include C1" in result.stderr, "JIT unavailable")
        return
    require(result.returncode == 0 and "42" in result.stdout.splitlines()
            and "JIT on compiled=2 native_calls=1 " in result.stdout
            and "direct_calls=0 resumed=0 guard_failures=0 compile_failures=0" in result.stdout, "JIT inline: " + result.stdout + result.stderr)
    script.write_text("int Sum(int n) { int s=0; for(int i in 0,n) s+=i; return s; }\nprint(Sum(10));\n", encoding="utf-8")
    result = run("--file", script, "--jit", "on", "--stats")
    require(result.returncode == 0 and "45" in result.stdout.splitlines()
            and "JIT on compiled=2 native_calls=2 " in result.stdout
            and "direct_calls=1 resumed=0 guard_failures=0 compile_failures=0" in result.stdout, "JIT enabled: " + result.stdout + result.stderr)
    result = run("--jit", "on", "--debug", "--stats", "--file", script)
    require(result.returncode == 2 and "does not support debugging" in result.stderr
            and "45" not in result.stdout.splitlines(), "JIT debug rejected")
    for command in ("--debug-smoke", "--dap", "--profile"):
        result = run("--jit", "on", command)
        require(result.returncode == 2 and "--jit on does not support" in result.stderr, "strict JIT " + command)


def check_unity_schema(root, bridge):
    schema = root / "actor.json"
    result = subprocess.run([str(bridge), "--export-schema", schema.name], cwd=root,
                            capture_output=True, text=True, timeout=20)
    require(result.returncode == 0, "C schema export: " + result.stdout + result.stderr)
    document = json.loads(schema.read_text(encoding="utf-8"))
    require(document["format"] == "NeoCore.HostSchema" and
            len(document["globals"]) == 1 and set(document["globals"][0]) == {"name", "type"} and
            "987654321" not in json.dumps(document), "schema excludes runtime identity")
    app = root / "actor.nc"
    text = "Vector3 p = GameObject.Position;\nint level = LEVEL;\n"
    app.write_text(text, encoding="utf-8")
    result = run("--host", schema, "--check", app)
    require(result.returncode == 0, "compile exported property and define: " + result.stderr)
    require(not lsp(schema, app, text), "LSP understands exported globals and defines")
    _, items = lsp(schema, app, "GameObject.", query=("completion", len("GameObject.")))
    require("Position" in {item["label"] for item in items["items"]}, "exported property completion")
    app.write_text("GameObject.Position = Vector3(1,2,3);", encoding="utf-8")
    result = run("--host", schema, "--check", app)
    require(result.returncode != 0 and "host property is read-only" in result.stderr, "preserve read-only access: " + result.stderr)


def check_debug_host(root, schema):
    # 구현 파일과 진입 파일이 서로 다른 모듈이어도 실제 소스 이름으로 멈춰야 한다.
    shared = root / "shared"
    shared.mkdir()
    (shared / "helper.nc").write_text("public int Value(){\n return 17;\n}", encoding="utf-8")
    data = root / "data files"
    data.mkdir()
    (data / "tag.txt").write_text("host:", encoding="utf-8")
    mock = root / "mock.nc"
    mock.write_text('void Log(Services self,string text){\n print(Headless.ReadText("tag.txt") .. text);\n}\n'
                    'Headless.Bind("Services.Log",Log);', encoding="utf-8")
    app = root / "entry.nc"
    app.write_text('import helper;\nint n=helper.Value();\nServices.Log("value=" .. n);', encoding="utf-8")
    flags = ["--host", str(schema), "--host-impl", str(mock), "--resource-root", str(data)]
    for plain in (False, True):
        dap = Session(console, "--dap", root, flags)
        try:
            initialize(dap)
            reply = dap.response(dap.request("launch", {"program": str(app), "libPath": "shared", "noDebug": plain}))
            require(reply["success"], str((reply, dap.history)))
            if not plain:
                dap.wait(lambda m: m.get("event") == "initialized")
                points = [(app, 2), (shared / "helper.nc", 2), (app, 3), (mock, 2)]
                for file, lines in [(app, [2, 3]), (shared / "helper.nc", [2]), (mock, [2])]:
                    reply = dap.response(dap.request("setBreakpoints", {
                        "source": {"path": str(file)}, "breakpoints": [{"line": line} for line in lines]}))
                    require(all(p["verified"] for p in reply["body"]["breakpoints"]), str((file, reply)))
                dap.response(dap.request("configurationDone"))
                for file, line in points:
                    dap.stop("breakpoint")
                    frame = dap.response(dap.request("stackTrace"))["body"]["stackFrames"][0]
                    require(pathlib.Path(frame["source"]["path"]) == file and frame["line"] == line, str(frame))
                    dap.response(dap.request("continue", {"threadId": 1}))
            dap.wait(lambda m: m.get("event") == "terminated")
            dap.exit_cleanly()
            output = "".join(m["body"]["output"] for m in dap.history if m.get("event") == "output")
            require(output.count("host:value=17") == 1, output)
        finally:
            dap.close()

    # 스키마만 제공하면 컴파일은 성공하고 구현이 없는 멤버에 도달할 때 중단한다.
    dap = Session(console, "--dap", root, ["--host", str(schema)])
    try:
        initialize(dap)
        reply = dap.response(dap.request("launch", {"program": str(app), "libPath": str(shared)}))
        require(reply["success"], str(reply))
        dap.wait(lambda m: m.get("event") == "initialized")
        dap.response(dap.request("configurationDone"))
        stopped = dap.stop("exception")
        require("no host implementation: Services.Log" in stopped["body"]["description"], str(stopped))
        dap.response(dap.request("disconnect"))
        dap.exit_cleanly()
    finally:
        dap.close()

    # 잘못된 설정에서도 DAP 메시지로 실패하고 구현 파일의 진단 위치를 유지한다.
    mock.write_text("int bad = MissingValue;", encoding="utf-8")
    for args, expected in [(flags, "MissingValue"), (["--host", "absent.json"], "absent.json"),
                           (["--host", str(schema), "--host-impl", "absent.nc"], "absent.nc")]:
        dap = Session(console, "--dap", root, args)
        try:
            initialize(dap)
            reply = dap.response(dap.request("launch", {"program": str(app), "libPath": str(shared)}))
            require(not reply["success"] and any(expected in m["body"]["output"] for m in dap.history
                    if m.get("event") == "output"), str(dap.history))
            if args == flags:
                event = next(m["body"] for m in dap.history if m.get("event") == "neoCoreCompileError")
                require(pathlib.Path(event["source"]["path"]) == mock and event["line"] == 1, str(event))
            dap.response(dap.request("disconnect"))
            dap.exit_cleanly()
        finally:
            dap.close()


def check_host_entry(root, schema):
    doc = json.loads(schema.read_text(encoding="utf-8-sig"))
    types = doc["types"]
    parent = next(g["type"] for g in doc["globals"] if g["name"] == "this")
    mover = len(types)
    types.append(dict(types[parent], name="Mover", element=parent))
    number = next(i for i, t in enumerate(types) if t["kind"] == "Float")
    void = next(i for i, t in enumerate(types) if t["kind"] == "Void")
    doc["version"] = 5
    doc["members"].extend([
        dict(kind="property", owner=mover, name="Speed", type=number, readable=True, writable=True),
        dict(kind="method", owner=mover, name="Move", event="", returnType=void, parameters=[number])])
    host, impl, app = root / "mover.json", root / "motion.nc", root / "move.nc"
    host.write_text(json.dumps(doc), encoding="utf-8")
    flags = ["--host", str(host), "--host-impl", str(impl)]
    mock = """float speed=0.0;
float GetSpeed(Mover self){return speed;}
void SetSpeed(Mover self,float value){speed=value;}
void Move(Mover self,float value){print("move " .. value);}
Headless.Bind("Mover.Speed.get",GetSpeed);
Headless.Bind("Mover.Speed.set",SetSpeed);
Headless.Bind("Mover.Move",Move);
print("init " .. (this is Mover));
Headless.SetGlobal_this(Headless.New_Mover());
"""
    source = ("struct Row{int n;};Row row=Row(3);\nMover mover=this as Mover;\n"
              "if(mover!=null){mover.Speed=float(row.n);\n    mover.Move(mover.Speed);}\n"
              "export int score=0;\nexport void Tick(){}\nvoid Unused(){}")
    impl.write_text(mock, encoding="utf-8-sig")
    app.write_text(source, encoding="utf-8-sig")
    result = run("--host", host, "--check", app)
    require(result.returncode == 0, "same application checks without a mock: " + result.stderr)
    result = run("--host", host, "--file", app)
    require(result.returncode == 0 and not result.stdout, "the default base object fails the cast: " + result.stderr)
    result = run(*flags, "--check", app, "--warn-unused")
    require(result.returncode == 0 and "init " not in result.stdout and len(result.stderr.splitlines()) == 1
            and "move.nc:7:" in result.stderr and "unused function 'Unused'" in result.stderr,
            "checking retains entry exports without running the implementation: " + result.stderr)
    result = run(*flags, "--emit-backend", app)
    require(result.returncode == 0 and "$neocore_mock_" in result.stdout, "emit app using a mock: " + result.stderr)
    for debug in ([], ["--debug"]):
        result = run(*flags, *debug, "--file", app)
        require(result.returncode == 0 and result.stdout.splitlines() == ["init false", "move 3"],
                "mock explicitly supplies a Mover before application initialization: " + result.stdout + result.stderr)
    errors = lsp(host, app, source, impl)
    require(not errors, "LSP accepts the explicit cast: " + repr(errors))
    for text, derived in [("this.", False), ("Mover mover=this as Mover;mover.", True)]:
        _, items = lsp(host, app, text, impl, query=("completion", len(text)))
        labels = {item["label"] for item in items["items"]}
        require("Id" in labels and ("Speed" in labels) == derived and ("Move" in labels) == derived,
                "completion uses the declared receiver type: " + repr(labels))
    _, items = lsp(host, app, "this.\nGameObject node=this;", impl, query=("completion", len("this.")))
    require("Position" in {item["label"] for item in items["items"]}, "host member before a declaration")
    _, hover = lsp(host, app, 'this.Position\nthis.Name="a";', impl, query=("hover", len("this.Pos")))
    require(hover and "Vector3 this.Position" in hover["contents"]["value"], "host hover before a statement")
    errors = lsp(host, app, "this.Speed=1.0;", impl)
    require(len(errors) == 1 and "Speed" in errors[0]["message"], "no implicit narrowing in LSP: " + repr(errors))
    errors = lsp(host, app, source + "\nprint(missingName);", impl)
    require(len(errors) == 1 and errors[0]["range"]["start"]["line"] == 7 and "missingName" in errors[0]["message"],
            "LSP reports the actual application error: " + repr(errors))
    invalid = "struct Row{int n;};Row wrong=1;"
    message = "cannot convert 'int' to 'Row'"
    bad = root / "rows.nc"
    bad.write_text(invalid, encoding="utf-8")
    result = run(*flags, "--check", bad)
    require(result.returncode == 1 and message in result.stderr, "application type names in CLI: " + result.stderr)
    errors = lsp(host, bad, invalid, impl)
    require(len(errors) == 1 and errors[0]["message"] == message, "application type names in LSP: " + repr(errors))

    dap = Session(console, "--dap", root, flags)
    try:
        initialize(dap)
        reply = dap.response(dap.request("launch", {"program": str(app)}))
        require(reply["success"], str((reply, dap.history)))
        dap.wait(lambda m: m.get("event") == "initialized")
        reply = dap.response(dap.request("setBreakpoints", {"source": {"path": str(app)}, "breakpoints": [{"line": 4}]}))
        require(reply["body"]["breakpoints"][0]["verified"], str(reply))
        dap.response(dap.request("configurationDone"))
        dap.stop("breakpoint")
        frame = dap.response(dap.request("stackTrace"))["body"]["stackFrames"][0]
        require(pathlib.Path(frame["source"]["path"]) == app and frame["line"] == 4, str(frame))
        row = evaluate(dap, "row", frame["id"])
        require(row["type"] == row["result"] == "Row", "application type name in debugger: " + str(row))
        dap.response(dap.request("continue", {"threadId": 1}))
        dap.wait(lambda m: m.get("event") == "terminated")
        dap.exit_cleanly()
        output = "".join(m["body"]["output"] for m in dap.history if m.get("event") == "output")
        require("init false" in output and "move 3" in output, output)
    finally:
        dap.close()

    app.write_text(source + "\nimport motion as alias;", encoding="utf-8")
    result = run(*flags, "--file", app)
    require(result.returncode == 0 and result.stdout.splitlines() == ["init false", "move 3"],
            "explicit import shares one implementation: " + result.stdout + result.stderr)
    impl.write_text(mock + "\nHeadless.SetGlobal_this(Headless.New_GameObject());", encoding="utf-8")
    result = run(*flags, "--file", app)
    require(result.returncode == 0 and result.stdout.splitlines() == ["init false"],
            "replacing this with a base object skips the guarded call: " + result.stdout + result.stderr)
    impl.write_text(mock, encoding="utf-8")
    for text in ("target Mover;", "this.Speed=1.0;"):
        app.write_text(text, encoding="utf-8")
        for options in (["--host", str(host)], flags):
            result = run(*options, "--check", app)
            require(result.returncode == 1 and "move.nc:1:" in result.stderr, "reject " + text + ": " + result.stderr)
    app.write_text(source, encoding="utf-8")
    impl.write_text("import move;", encoding="utf-8")
    for mode in ("--file", "--emit-backend"):
        result = run(*flags, mode, app)
        require(result.returncode == 1 and "cyclic module import" in result.stderr, "implementation cannot launch its own dependency")
    dap = Session(console, "--dap", root, flags)
    try:
        initialize(dap)
        reply = dap.response(dap.request("launch", {"program": str(app)}))
        errors = [m["body"] for m in dap.history if m.get("event") == "neoCoreCompileError"]
        require(not reply["success"] and any("cyclic module import" in e["message"] for e in errors),
                "debug launch rejects the cycle: " + repr((reply, errors)))
    finally:
        dap.close()


def check_host_dependency(root, schema):
    impl = root / "startup.nc"
    bridge = root / "bridge.nc"
    shared = root / "shared.nc"
    entry = root / "entry.nc"
    flags = ["--host", schema, "--host-impl", impl]
    (root / "values.nc").write_text("public int Answer(){return 7;}", encoding="utf-8")
    good = "import values; public int Read(){return values.Answer();}"
    bad = "public int Read(){\n    return missing;\n}"
    bridge.write_text("import shared; public int Read(){return shared.Read();}", encoding="utf-8")
    entry.write_text("import shared; print(shared.Read());", encoding="utf-8")
    for module in ("shared", "bridge"):
        impl.write_text("import " + module + " as lib; int saved=lib.Read();", encoding="utf-8")
        shared.write_text(good, encoding="utf-8")
        result = run(*flags, "--file", entry)
        require(result.returncode == 0 and result.stdout.strip() == "7", "run with common dependency: " + result.stderr)
        result = run(*flags, "--check", shared)
        require(result.returncode == 0, "check " + module + " dependency: " + result.stderr)
        errors = lsp(schema, shared, bad, impl, diagnostic_uri=shared.as_uri())
        require(len(errors) == 1 and "unknown variable 'missing'" in errors[0]["message"] and
                errors[0]["range"]["start"]["line"] == 1, "unsaved dependency error: " + repr(errors))
        shared.write_text(bad, encoding="utf-8")
        result = run(*flags, "--warn-unused", "--check", shared)
        require(result.returncode == 1 and "shared.nc:2:" in result.stderr and "unknown variable 'missing'" in result.stderr,
                "diagnose the checked dependency: " + result.stderr)
        require(not lsp(schema, shared, good, impl), "the corrected buffer overrides the broken file")

    # 실제로 구현 파일을 다시 가져오면 간접 순환이므로 검사와 편집기 모두 거부한다.
    cycle = "import startup; " + good
    shared.write_text(cycle, encoding="utf-8")
    result = run(*flags, "--check", shared)
    require(result.returncode == 1 and "shared.nc:1:" in result.stderr and "cyclic module import" in result.stderr,
            "real implementation cycle: " + result.stderr)
    errors = lsp(schema, shared, cycle, impl, diagnostic_uri=shared.as_uri())
    require(any("cyclic module import" in e["message"] for e in errors), "cycle in editor: " + repr(errors))


def check_synchronous_bindings(root, schema):
    impl, app = root / "sync_mock.nc", root / "sync_app.nc"
    flags = ["--host", schema, "--host-impl", impl]
    source = ('list<int> items=[2,1];\n'
              'items.sort(fn(int a,int b)->bool { Services.Log("compare"); return a < b; });\n'
              'print(items[0]);')
    app.write_text(source, encoding="utf-8")
    prelude = ('import system; import coroutine;\n'
               'void Done(bool ok,string text){} void Task(){}\n'
               'AsyncRequest r=system.async_create(); coroutine<fn()->void> co=coroutine.create(Task);\n')
    binding = 'Headless.Bind("Services.Log",Log);'
    for api, call in (("AsyncRequest.get", 'r.get(0,"unused",Done);'),
                      ("AsyncRequest.post", 'r.post(0,"unused","",Done);'),
                      ("AsyncRequest.wait", "r.wait();"),
                      ("system.async_poll", "system.async_poll();"),
                      ("coroutine.resume", "coroutine.resume(co);"),
                      ("coroutine.close", "coroutine.close(co);")):
        mock = (prelude + "void Helper(){ " + call + " }\n"
                + "void Log(Services self,string text){ Helper(); }\n" + binding)
        impl.write_text(mock, encoding="utf-8")
        result = run(*flags, "--check", app)
        require(result.returncode == 1 and "sync_mock.nc:4:" in result.stderr and
                "must be synchronous" in result.stderr and api in result.stderr,
                f"reject {api} in a reachable helper: {result.stderr}")
        errors = lsp(schema, impl, mock, impl, diagnostic_uri=impl.as_uri())
        require(len(errors) == 1 and errors[0]["range"]["start"]["line"] == 3 and
                "must be synchronous" in errors[0]["message"] and api in errors[0]["message"],
                f"LSP identifies {api} in the implementation: {errors}")

    # 같은 이름의 요청 닫기와 상태 조회, 나중에 실행할 콜백 저장은 동기 호출에서도 허용한다.
    impl.write_text(prelude + """
fn()->void saved=null;
void Log(Services self,string text){
    r.add_header("X-Test","value");
    r.status_code();
    r.close();
    coroutine.status(co);
    saved=fn()->void { system.async_poll(); };
}
public void Fire(){ saved(); }
""" + binding, encoding="utf-8")
    app.write_text("import sync_mock; import system;\n" + source + "\nsync_mock.Fire(); system.async_poll();", encoding="utf-8")
    result = run(*flags, "--file", app)
    require(result.returncode == 0 and result.stdout.strip() == "1",
            "synchronous APIs and deferred callbacks: " + result.stdout + result.stderr)


def check_setter_stack(root, schema):
    mock, app = root / "setter.nc", root / "change.nc"
    mock.write_text("""GameObject node=Headless.New_GameObject();
string name="";
void SetName(GameObject self,string value){
    name=value;
}
Headless.Bind("GameObject.Name.set",SetName);
Headless.SetGlobal_this(node);
""", encoding="utf-8")
    # 깊은 호출은 setter, Change 61개, Outer, 전역으로 사용자 프레임이 정확히 64개다.
    # 도우미를 개수에 포함하면 맨 바깥 사용자 프레임이 사라진다.
    for depth in (0, 60):
        app.write_text("""void Change(int depth){
    int ticket=depth+7;
    if(depth>0){Change(depth-1);return;}
    this.Name="changed";
    print(ticket);
}
void Outer(){Change(%d);}
Outer();
""" % depth, encoding="utf-8")
        dap = Session(console, "--dap", root, ["--host", str(schema), "--host-impl", str(mock)])
        try:
            initialize(dap)
            reply = dap.response(dap.request("launch", {"program": str(app)}))
            require(reply["success"], str(reply))
            dap.wait(lambda m: m.get("event") == "initialized")
            target = mock if depth else app
            reply = dap.response(dap.request("setBreakpoints", {
                "source": {"path": str(target)}, "breakpoints": [{"line": 4}]}))
            require(reply["body"]["breakpoints"][0]["verified"], str(reply))
            dap.response(dap.request("configurationDone"))
            dap.stop("breakpoint")
            if not depth:
                dap.response(dap.request("stepIn", {"threadId": 1}))
                dap.stop("step")
            trace = dap.response(dap.request("stackTrace", {"threadId": 1}))["body"]
            frames = trace["stackFrames"]
            expected = ["SetName"] + ["Change"] * (depth + 1) + ["Outer", "##_global"]
            require(trace["totalFrames"] == len(expected) and [f["name"] for f in frames] == expected,
                    "show only user frames in a property setter: " + str([f["name"] for f in frames]))
            require(pathlib.Path(frames[0]["source"]["path"]) == mock and frames[0]["line"] == 4 and
                    pathlib.Path(frames[1]["source"]["path"]) == app and frames[1]["line"] == 4,
                    "setter and caller retain their source locations")
            # 필터링한 프레임 ID로 서로 다른 재귀 단계의 지역 변수와 Watch를 조회한다.
            for level in sorted({0, depth}):
                frame_id = frames[level + 1]["id"]
                scopes = dap.response(dap.request("scopes", {"frameId": frame_id}))["body"]["scopes"]
                local = children(dap, scopes[0]["variablesReference"])
                require(local["ticket"]["value"] == str(level + 7) and
                        evaluate(dap, "depth", frame_id)["result"] == str(level), str(local))
            dap.response(dap.request("continue", {"threadId": 1}))
            dap.wait(lambda m: m.get("event") == "terminated")
            dap.exit_cleanly()
        finally:
            dap.close()


def check_struct_property_writes(root, schema):
    # 실제 호스트와 동일하게 스크립트 바인딩에서도 필드 대입은 구조체 전체를 한 번만 저장한다.
    document = json.loads(schema.read_text(encoding="utf-8-sig"))
    types = document["types"]
    owner = next(i for i, t in enumerate(types) if t["name"] == "GameObject")
    record = next(i for i, t in enumerate(types) if t["name"] == "HostRecord")
    document["members"].append(dict(owner=owner, name="stats", kind="property",
                                    type=record, readable=True, writable=True))
    extended = root / "property.json"
    extended.write_text(json.dumps(document), encoding="utf-8")
    impl = root / "property_host.nc"
    impl.write_text("""
HostRecord saved=HostRecord();
saved.id=100;
HostRecord Read(GameObject self){print("get");return saved;}
void Write(GameObject self,HostRecord value){print("set");saved=value;}
Headless.Bind("GameObject.stats.get",Read);
Headless.Bind("GameObject.stats.set",Write);
Headless.SetGlobal_this(Headless.New_GameObject());
""", encoding="utf-8")
    app = root / "property_app.nc"
    app.write_text("""
GameObject Target(){print("target");return this;}
int Amount(){print("amount");return 60;}
Target().stats.id=Amount();
fn()->int bump=fn()->int {return this.stats.id++;};
print(bump());
print(this.stats.id);
this.stats.name=null;
print(this.stats.name==null);
""", encoding="utf-8")
    args = ["--host", extended, "--host-impl", impl]
    for flags in ([], ["--debug"]):
        result = run(*args, *flags, "--file", app)
        require(result.returncode == 0 and result.stdout.splitlines() == [
            "amount", "target", "get", "set", "get", "set", "60", "get", "61", "get", "set", "get", "true"],
            "write struct properties through script bindings: " + result.stdout + result.stderr)
    impl.write_text(impl.read_text(encoding="utf-8").replace('Headless.Bind("GameObject.stats.set",Write);', ''),
                    encoding="utf-8")
    # 스키마에는 setter가 있어도 구현이 빠지면 실제 첫 쓰기에서 오류를 내야 한다.
    result = run(*args, "--file", app)
    require(result.returncode == 1 and "no host implementation: GameObject.stats.set" in result.stderr,
            "require the setter of a script-bound struct: " + result.stderr)


def check_output_failure(root):
    # Linux에서는 디스크가 가득 찬 경우를, 다른 환경에서는 쓰기가 금지된 표준 출력을 재현한다.
    source = root / "output.nc"
    sink = pathlib.Path("/dev/full")
    if sink.is_char_device():
        output = sink.open("wb", buffering=0)
    else:
        sink = root / "readonly.log"
        sink.touch()
        output = sink.open("rb")

    with output:
        def redirected(*args):
            return subprocess.run([console, *args], stdout=output, stderr=subprocess.PIPE, timeout=20)

        # 종료할 때 처음 쓰는 짧은 출력과 실행 도중 버퍼를 넘긴 긴 출력을 모두 확인한다.
        for lines in (1, 2500):
            source.write_text(f"for(int i in 0,{lines}){{print(i);}}", encoding="utf-8")
            for flags in ([], ["--flush"]):
                result = redirected("--file", source, *flags)
                require(result.returncode == 1 and result.stderr.splitlines() == [b"cannot write standard output"],
                        f"failed script output ({lines} lines, {flags}): {result}")
        for args in (["--check", source], ["--list"]):
            result = redirected(*args)
            require(result.returncode == 1 and result.stderr.splitlines() == [b"cannot write standard output"],
                    f"failed console output: {result}")

        # 이미 실패한 명령의 종료 코드와 구체적인 원인을 보존한다.
        result = redirected("--emit-backend", source)
        require(result.returncode == 1 and result.stderr.splitlines() == [b"cannot write backend output"],
                f"backend write error: {result}")
        require(redirected("--invalid-option").returncode == 2, "preserve usage error status")
        source.write_text('print("before");int zero=0;print(1/zero);', encoding="utf-8")
        result = redirected("--file", source, "--flush")
        require(result.returncode == 1 and b"division by zero" in result.stderr and
                b"cannot write standard output" not in result.stderr, f"preserve script error: {result}")


def lsp(schema, path, text, implementation=None, query=None, diagnostic_uri=None):
    messages = [
        {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}},
        {"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {"textDocument": {"uri": path.as_uri(), "languageId": "neocore", "version": 1, "text": text}}},
        {"jsonrpc": "2.0", "id": 2, "method": "shutdown", "params": {}},
        {"jsonrpc": "2.0", "method": "exit", "params": {}},
    ]
    if query is not None:
        method, character = query
        messages.insert(2, {"jsonrpc": "2.0", "id": 3, "method": "textDocument/" + method, "params": {
            "textDocument": {"uri": path.as_uri()}, "position": {"line": 0, "character": character}}})
    payload = b""
    for message in messages:
        body = json.dumps(message).encode("utf-8")
        payload += f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body
    arguments = [str(console), "--host", str(schema), "--lsp"]
    if implementation:
        arguments += ["--host-impl", str(implementation)]
    result = subprocess.run(arguments, input=payload, capture_output=True, timeout=20)
    require(result.returncode == 0, "host-aware LSP starts: " + result.stderr.decode("utf-8", errors="replace"))
    output = result.stdout
    diagnostics = []
    response = None
    while output:
        header, output = output.split(b"\r\n\r\n", 1)
        length = int(header.split(b":", 1)[1])
        message = json.loads(output[:length])
        output = output[length:]
        if message.get("method") == "textDocument/publishDiagnostics":
            if diagnostic_uri is None or message["params"]["uri"] == diagnostic_uri:
                diagnostics.extend(message["params"]["diagnostics"])
        if message.get("id") == 3:
            response = message.get("result")
    return diagnostics if query is None else (diagnostics, response)


implementation = '''import system;
map<string,int> store={};
map<int,Vector3> positions={};
map<int,fn(int)->void> callbacks={};
UserData data=Headless.New_UserData();
Resource resource=Headless.New_Resource();
GameObject node=Headless.New_GameObject();
void Log(Services self,string message){print(message);}
UserData Data(Services self){return data;}
Resource Resources(Services self){return resource;}
void SetInt(UserData self,string key,int value){store[key]=value;Services.Log("saved");}
int GetInt(UserData self,string key,int fallback){if(store.contains(key))return store[key];return fallback;}
string LoadText(Resource self,string path){return Headless.ReadText(path);}
int Id(GameObject self){return Headless.Id_GameObject(self);}
Vector3 Position(GameObject self){int id=Headless.Id_GameObject(self);if(positions.contains(id))return positions[id];return Vector3();}
void SetPosition(GameObject self,Vector3 value){positions[Headless.Id_GameObject(self)]=value;}
GameObject Find(GameObject self,string rid){return node;}
void Register(GameObject self,string event,fn(int)->void callback){callbacks[Headless.Id_GameObject(self)]=callback;}
public void Fire(GameObject self,int value){int id=Headless.Id_GameObject(self);if(callbacks.contains(id)){fn(int)->void callback=callbacks[id];if(callback!=null)callback(value);}}
public GameObject MakeNode(){return Headless.New_GameObject();}
public void Destroy(GameObject value){Headless.Destroy_GameObject(value);}
public HeadlessApi Api(){return Headless;}
Headless.Bind("Services.Log",Log);
Headless.Bind("Services.UserData",Data);
Headless.Bind("Services.Resource",Resources);
Headless.Bind("Services.UserData.SetInt",SetInt);
Headless.Bind("UserData.GetInt",GetInt);
Headless.Bind("Resource.LoadText",LoadText);
Headless.Bind("GameObject.Id.get",Id);
Headless.Bind("GameObject.Position.get",Position);
Headless.Bind("GameObject.Position.set",SetPosition);
Headless.Bind("GameObject.FindChildByRID",Find);
Headless.Bind("GameObject.AddEvent.OnClick",Register);
string name="";
string Name(GameObject self){return name;}
void SetName(GameObject self,string value){name=value;}
Headless.Bind("GameObject.Name.get",Name);
Headless.Bind("GameObject.Name.set",SetName);
Headless.SetGlobal_this(node);
'''

application = '''import system;
import fake;
int clicks=0;
void Check(bool value){if(!value){print("FAILED");int zero=0;print(1/zero);}}
void OnClick(int value){clicks+=value;}
fn(int)->void Callback(int base){return fn(int value)->void{clicks+=base+value;};}
Services.Log("mock log works");
Services.UserData.SetInt("score",KEY_TEST);
Check(Services.UserData.GetInt("score",0)==17);
Check(Services.UserData.GetInt("absent",9)==9);
Check(Services.UserData.GetInt("absent")==7);
struct Data{string name;int value;};
Data loaded=system.jsonDecode<Data>(Services.Resource.LoadText("data.json"));
Check(loaded.name=="테스트"&&loaded.value==7);
string nulText=Services.Resource.LoadText("embedded-nul.txt");
Check(nulText.len()==3&&nulText.sub(0,3).codepoint(2)==66);
Check(nulText.find(Services.Resource.LoadText("other-nul.txt"))==-1);
GameObject child=this.FindChildByRID("child");
child.Position.x=3;
Check(child.Position.x==3&&child.Id==this.Id);
child.AddEvent("OnClick",OnClick);
fake.Fire(child,5);
Check(clicks==5);
GameObject other=fake.MakeNode();
other.AddEvent("OnClick",Callback(3));
fake.Fire(other,7);
Check(clicks==15&&other.Id!=child.Id);
struct Link{GameObject target;int tag;};
list<Link> links=[Link(null,0)];
GameObject SwapLink(){links[0]=Link(null,50);return other;}
GameObject saved=(links[0].target=SwapLink());
Check(links[0].tag==50&&links[0].target!=null&&links[0].target.Id==other.Id&&saved.Id==other.Id);
Check(Services.Resource.LoadText("missing.json")==null);
print("HEADLESS_OK");
'''

with tempfile.TemporaryDirectory(prefix="neocore-host-") as temporary:
    root = pathlib.Path(temporary)
    if len(sys.argv) > 3:
        check_unity_schema(root, pathlib.Path(sys.argv[3]).resolve())
    check_jit(root)
    check_output_failure(root)
    schema = root / "host.json"
    result = subprocess.run([str(exporter), "--write", str(schema)], capture_output=True, text=True, timeout=20)
    require(result.returncode == 0, "export schema: " + result.stdout + result.stderr)
    check_host_dependency(root, schema)
    check_synchronous_bindings(root, schema)
    check_struct_property_writes(root, schema)
    check_host_entry(root, schema)
    check_debug_host(root, schema)
    check_setter_stack(root, schema)
    impl = root / "fake.nc"
    impl.write_text(implementation, encoding="utf-8-sig")
    app = root / "main.nc"
    app.write_text(application, encoding="utf-8-sig")
    invalid_schema = root / "bad-key.json"
    for kind, field, message in (("Map", "key", "map keys must be int, enum or string"),
                                 ("Set", "element", "set elements must be int, enum or string")):
        types_document = json.loads(schema.read_text(encoding="utf-8-sig"))
        types = types_document["types"]
        collection = next(t for t in types if t["kind"] == kind)
        collection[field] = next(i for i, t in enumerate(types) if t["kind"] == "Float")
        invalid_schema.write_text(json.dumps(types_document), encoding="utf-8")
        result = run("--host", invalid_schema, "--check", app)
        require(result.returncode != 0 and invalid_schema.name + ": " + message in result.stderr,
                "identify invalid collection in the schema file: " + result.stderr)
    (root / "data.json").write_text(json.dumps({"name": "테스트", "value": 7}, ensure_ascii=False), encoding="utf-8-sig")
    (root / "embedded-nul.txt").write_bytes(b"A\0B")
    (root / "other-nul.txt").write_bytes(b"A\0C")
    base = ["--host", schema, "--host-impl", impl, "--resource-root", root]
    for debug in ([], ["--debug"]):
        result = run(*base, *debug, "--file", app)
        require(result.returncode == 0 and "HEADLESS_OK" in result.stdout, "run typed script host: " + result.stdout + result.stderr)

    # 서로 참조하는 타입의 모든 경로를 전개하지 않고 리터럴의 대상과 서명만 확인한다.
    graph = json.loads(schema.read_text(encoding="utf-8-sig"))
    types = graph["types"]
    native = next(t for t in types if t["kind"] == "Native")
    integer = next(i for i, t in enumerate(types) if t["kind"] == "Int")
    first = len(types)
    count = 24
    for index in range(count):
        types.append(dict(native, name=f"Node{index}"))
        owner = first + index
        graph["members"].append(dict(owner=owner, name="Get", kind="method", event="",
                                     returnType=integer, parameters=[integer]))
        for offset, name in ((1, "Next"), (2, "Other")):
            graph["members"].append(dict(owner=owner, name=name, kind="property",
                                         type=first + (index + offset) % count, readable=True, writable=False))
    graph["globals"].append(dict(name="root", type=first))
    graph_schema = root / "graph.json"
    graph_schema.write_text(json.dumps(graph), encoding="utf-8")
    graph_impl = root / "graph_host.nc"
    graph_app = root / "graph_app.nc"
    graph_impl.write_text("""
Node1 NextNode(Node0 self){return Headless.New_Node1();}
Node3 OtherNode(Node1 self){return Headless.New_Node3();}
int Get(Node3 self,int x){return x+1;}
Headless.Bind("root.Next",NextNode);
Headless.Bind("root.Next.Other.get",OtherNode);
Headless.Bind("root.Other.Next.Get",Get);
""", encoding="utf-8")
    graph_args = ["--host", graph_schema, "--host-impl", graph_impl]
    graph_app.write_text('print(root.Next.Other.Get(41));', encoding="utf-8")
    result = run(*graph_args, "--file", graph_app)
    require(result.returncode == 0 and result.stdout.strip() == "42", "shared graph path: " + result.stderr)
    start = 'Headless.Bind("root.Next.Other.Get", '
    _, info = lsp(graph_schema, graph_impl, start, graph_impl, query=("signatureHelp", len(start)))
    require(info and info["activeParameter"] == 1 and "fn(Node3, int) -> int" in info["signatures"][0]["label"],
            f"Bind resolves the owner and signature through the graph: {info}")
    _, items = lsp(graph_schema, graph_impl, "Headless.", graph_impl, query=("completion", len("Headless.")))
    require(sum(item["label"] == "Bind" for item in items["items"]) == 1, "one compile-time Bind completion")
    for path, issue in (("root.Next.Other.Get", "already defined"), ("Node3.Get", "already defined"),
                        ("root.Next.Bad.Get", "unknown host implementation member"),
                        ("root.Next.Other.Get.extra", "unknown host implementation member"),
                        ("root." + "Next." * count + "Get", "unknown host implementation member")):
        graph_impl.write_text('int Get(Node3 self,int x){return x;}Headless.Bind("root.Other.Next.Get",Get);'
                              f'Headless.Bind("{path}",Get);', encoding="utf-8")
        result = run(*graph_args, "--check", graph_app)
        require(result.returncode == 1 and issue in result.stderr, path + ": " + result.stderr)

    # 다른 Headless 호출이 전역 조회의 반환 타입을 대신 등록하지 못하도록 Bind만 사용한다.
    bind_only = root / "bind_only.nc"
    bind_only.write_text('''
string stored="";
GameObject Find(GameObject self,string rid){return self;}
string Read(GameObject self){return stored;}
void Write(GameObject self,string value){stored=value;}
void Log(Services self,string value){print(value);}
Headless.Bind("GameObject.FindChildByRID",Find);
Headless.Bind("GameObject.Name.get",Read);
Headless.Bind("GameObject.Name.set",Write);
Headless.Bind("Services.Log",Log);
''', encoding="utf-8")
    bound_app = root / "bound.nc"
    bind_args = ["--host", schema, "--host-impl", bind_only]
    for debug in ([], ["--debug"]):
        bound_app.write_text('this.Name="bound";Services.Log(this.FindChildByRID("child").Name);', encoding="utf-8")
        result = run(*bind_args, *debug, "--file", bound_app)
        require(result.returncode == 0 and result.stdout.strip() == "bound",
                "Bind alone supports methods and property access: " + result.stdout + result.stderr)
        bound_app.write_text('GameObject missing=null;print(missing.Name);', encoding="utf-8")
        result = run(*bind_args, *debug, "--file", bound_app)
        require(result.returncode == 1 and "cannot access a null host object" in result.stderr,
                "Bind alone still validates null receivers: " + result.stderr)
        require(result.stderr.count(" [IP(") == 1 and "$neocore_" not in result.stderr,
                "only the caller of a generated Bind wrapper is visible: " + result.stderr)

    progress = root / "progress.nc"
    progress.write_text('print("ready"); while (Services.Resource.LoadText("resume") == null) sleep(10); print("done");', encoding="utf-8")
    log = root / "progress.log"
    with log.open("wb") as output, subprocess.Popen([console, *base, "--file", progress, "--flush"], stdout=output) as child:
        try:
            deadline = time.monotonic() + 10
            while log.read_bytes().splitlines() != [b"ready"]:
                if child.poll() is not None or time.monotonic() >= deadline:
                    raise AssertionError("redirected print did not arrive before resume")
                time.sleep(0.01)
        finally:
            (root / "resume").touch()
            child.wait(timeout=10)
    require(child.returncode == 0 and log.read_bytes().splitlines() == [b"ready", b"done"], "flush preserves redirected output")

    writer = root / "writer.nc"
    writer.write_text('public bool Save(string p,string s){return Headless.WriteText(p,s);}\n'
                      'public string Load(string p){return Headless.ReadText(p);}\n'
                      'public string ErrorText(){return Headless.LastError();}', encoding="utf-8")
    output_dir = root / "output"
    output_dir.mkdir()
    (output_dir / "nested").mkdir()
    target = output_dir / "nested" / "state.json"
    script = root / "save.nc"
    write_args = ["--host", schema, "--host-impl", writer, "--resource-root", root]

    def save_source(body):
        script.write_text("import writer;\n" + body, encoding="utf-8")

    def save_call(path, text):
        return "print(writer.Save(" + json.dumps(path, ensure_ascii=False) + "," + json.dumps(text, ensure_ascii=False) + "));print(writer.ErrorText());\n"

    sample = "첫 줄\nsecond line\n"
    save_source(save_call("nested/state.json", sample))
    result = run(*write_args, "--file", script)
    require(result.returncode == 0 and result.stdout.startswith("false\n") and "--output-root" in result.stdout
            and not target.exists(), "writes require an explicit output root: " + result.stdout)
    result = run(*write_args, "--file", script, "--output-root", root / "missing-root")
    require(result.returncode != 0 and "--output-root" in result.stderr and not (root / "missing-root").exists(),
            "the output root must already exist")
    write_args += ["--output-root", output_dir]
    result = run(*write_args, "--check", script)
    require(result.returncode == 0 and not target.exists(), "checking WriteText never creates files")
    for contents in (sample, "", sample):
        save_source(save_call("nested/state.json", contents))
        result = run(*write_args, "--file", script)
        require(result.returncode == 0 and result.stdout == "true\n\n" and target.read_bytes() == contents.encode("utf-8"),
                "create or replace complete UTF-8 file: " + result.stdout + result.stderr)

    save_source(save_call(r"nested\정상..이름.txt", "ok"))
    result = run(*write_args, "--file", script)
    valid_file = target.parent / "정상..이름.txt"
    require(result.returncode == 0 and valid_file.read_bytes() == b"ok", "accept ordinary dotted names and backslash separators")

    io_args = ["--host", schema, "--host-impl", writer, "--resource-root", output_dir]

    def load_call(path):
        return "print(writer.Load(" + json.dumps(path, ensure_ascii=False) + "));print(writer.ErrorText());\n"

    ordinary = ["null.txt", "COM10", "lpt1data.log", ".NUL", "save.NUL", "com¹data", "AUXiliary"]
    if os.name == "nt":
        null_names = ["NUL", "nested/nul", "nested/nUl.txt", r"nested\NUL.tar.gz", "nul  .txt"]
        devices = null_names + ["Con", "pRn.dat", "AUX", "conin$", "CONOUT$.log", "NUL/info",
                                r"nested\CoM1.txt\state.json", "nested/lpt²/save"]
        devices += [prefix + digit for prefix in ("Com", "lpT") for digit in "0123456789¹²³"]
        # 읽기는 출력 폴더를 지정하지 않아도 같은 규칙을 적용한다. 실제 콘솔이나 포트를 열지 않는다.
        reads = null_names + ["NUL. ", "nested/PRN.txt/file", r"aux\state", "lpt³/data"]
        save_source("".join(load_call(path) for path in reads) + load_call("nested/정상..이름.txt"))
        result = run(*io_args, "--file", script)
        lines = result.stdout.splitlines()
        require(result.returncode == 0 and lines[::2] == ["null"] * len(reads) + ["ok"]
                and all("reserved Windows device" in msg for msg in lines[1:-1:2]) and lines[-1] == "",
                "device reads return null and explain the failure: " + result.stdout + result.stderr)
        (output_dir / "path.bin").write_bytes(b"NUL\0suffix")
        save_source('string p=writer.Load("path.bin");print(writer.Load(p));print(writer.ErrorText());'
                    'print(writer.Save(p,"bad"));print(writer.ErrorText());')
        result = run(*io_args, "--output-root", output_dir, "--file", script)
        lines = result.stdout.splitlines()
        require(result.returncode == 0 and len(lines) == 4 and lines[::2] == ["null", "false"]
                and "NUL" in lines[1] and lines[3],
                "a NUL byte cannot truncate a path to a device name: " + result.stdout + result.stderr)
        before = set(output_dir.rglob("*"))
        save_source("".join(save_call(path, "bad") for path in devices))
        result = run(*write_args, "--file", script)
        lines = result.stdout.splitlines()
        require(result.returncode == 0 and lines[::2] == ["false"] * len(devices)
                and all("reserved Windows device" in msg for msg in lines[1::2]) and set(output_dir.rglob("*")) == before,
                "device writes fail before touching any file: " + result.stdout + result.stderr)
    else:
        ordinary += ["NUL", "con.txt", "LPT0", "COM².dat"]

    save_source("".join(save_call(name, "data") + load_call(name) for name in ordinary))
    result = run(*io_args, "--output-root", output_dir, "--file", script)
    require(result.returncode == 0 and result.stdout == "true\n\ndata\n\n" * len(ordinary),
            "ordinary names round trip through the same root: " + result.stdout + result.stderr)

    outside = root / "outside"
    outside.mkdir()
    sentinel = outside / "keep"
    sentinel.write_bytes(b"original")
    junction = output_dir / "link"
    if os.name == "nt":
        import _winapi
        _winapi.CreateJunction(str(outside), str(junction))
    else:
        junction.symlink_to(outside, target_is_directory=True)
    rejected = ["../outside/keep", "nested/../../outside/keep", "nested/../nested/state.json",
                "./abc/", "./nested/state.json", "nested/./state.json", r"nested\..\nested\state.json",
                r".\nested\state.json", "/absolute", r"C:\absolute", r"\\server\share\x",
                "nested/state.json:stream", "nested//x", "nested/", "", None, "missing/x",
                str(sentinel.resolve()), "link", "link/keep", "link/new", "nested"]
    if os.name != "nt":
        (output_dir / "leaf-link").symlink_to(sentinel)
        rejected.append("leaf-link")
    save_source("".join(save_call(name, "bad") for name in rejected) + save_call("nested/state.json", None)
                + save_call("후속.txt", "ok"))
    result = run(*write_args, "--file", script)
    lines = result.stdout.splitlines()
    require(result.returncode == 0 and lines[::2] == ["false"] * (len(rejected) + 1) + ["true"]
            and all(lines[1:-1:2]) and lines[-1] == "", "invalid paths fail with LastError; success clears it: " + result.stdout + result.stderr)
    require(target.read_bytes() == sample.encode("utf-8") and sentinel.read_bytes() == b"original"
            and not (outside / "new").exists() and (output_dir / "후속.txt").read_bytes() == b"ok", "writes confined to output root")

    linked_file = output_dir / "checkpoint-link.json"
    os.link(sentinel, linked_file)
    save_source(save_call(linked_file.name, "replacement"))
    result = run(*write_args, "--file", script)
    require(result.returncode == 0 and result.stdout == "true\n\n" and linked_file.read_bytes() == b"replacement"
            and sentinel.read_bytes() == b"original", "replacing a hard link changes only the in-root directory entry")

    save_source(save_call("nested/state.json", "X" * 8192))
    if os.name == "nt":
        target.chmod(stat.S_IREAD)
        try:
            result = run(*write_args, "--file", script)
        finally:
            target.chmod(stat.S_IWRITE)
    else:
        import resource
        import signal
        def limit_output():
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
            resource.setrlimit(resource.RLIMIT_FSIZE, (4096, 4096))
        result = subprocess.run([console, *write_args, "--file", script], capture_output=True, text=True,
                                encoding="utf-8", preexec_fn=limit_output, timeout=20)
    require(result.returncode == 0 and result.stdout.startswith("false\n") and target.read_bytes() == sample.encode("utf-8")
            and set(target.parent.iterdir()) == {target, valid_file}, "failed save preserves old file and cleans temporary file: " + result.stdout + result.stderr)
    save_source('Headless.WriteText("forbidden","data");')
    result = run(*write_args, "--check", script)
    require(result.returncode == 1 and "only available in the implementation module" in result.stderr,
            "application cannot write directly: " + result.stderr)
    # 호스트 속성 setter에 넘긴 Vector3·string은 호출이 끝나면 해제되어야 한다. 끝난 뒤 남은 개수가 0이어야 한다.
    leak = root / "setter_leak.nc"
    leak.write_text('for(int i in 0,1000){Vector3 p=this.Position;p.x+=1.0;this.Position=p;this.Name="n"..string(i);}'
                    'print("SETTERS_DONE "..this.Name);', encoding="utf-8-sig")
    for debug in ([], ["--debug"]):
        result = run(*base, *debug, "--stats", "--file", leak)
        output = result.stdout + result.stderr
        line = next((item for item in output.splitlines() if item.startswith("[ALLOC] process-global")), "")
        require(result.returncode == 0 and "SETTERS_DONE n999" in output and " str=0 " in line and " vec=0 " in line,
                "host property setters release Vector3 and string values: " + line + result.stderr)
    result = run(*base, "--warn-unused", "--check", app)
    require(result.returncode == 0 and "HEADLESS_OK" not in result.stdout, "unused check accepts host app without running it: " + result.stdout + result.stderr)
    require("unused function 'Log'" not in result.stderr and "unused function 'Register'" not in result.stderr,
            "host implementation bindings count as function-value uses: " + result.stderr)
    result = run(*base, "--emit-backend", app)
    require(result.returncode == 0 and "$neocore_mock_" in result.stdout, "emit direct mock wrappers: " + result.stderr)
    plain = root / "check.nc"
    plain.write_text('Services.UserData.SetInt("x",KEY_TEST);', encoding="utf-8")
    result = run("--check", plain, "--host", schema)
    require(result.returncode == 0, "schema-only checking: " + result.stderr)
    result = run("--file", plain, "--host", schema, "--debug")
    require(result.returncode == 1 and "no host implementation: Services.UserData.get" in result.stderr, "missing implementation traps at first member: " + result.stderr)
    plain.write_text('print(KEY_TEST);', encoding="utf-8")
    result = run("--file", plain, "--host", schema)
    require(result.returncode == 0 and result.stdout.strip() == "17", "non-host execution and imported defines: " + result.stderr)
    forbidden = root / "forbidden.nc"
    forbidden.write_text('Headless.ReadText("data.json");', encoding="utf-8")
    result = run(*base, "--check", forbidden)
    require(result.returncode == 1 and "only available in the implementation module" in result.stderr, "ordinary game modules cannot access console helpers: " + result.stderr)
    forbidden.write_text('import fake;HeadlessApi api=fake.Api();api.ReadText("data.json");', encoding="utf-8")
    result = run(*base, "--check", forbidden)
    require(result.returncode == 1 and "only available in the implementation module" in result.stderr, "helper object aliases cannot bypass module scope: " + result.stderr)
    broken = root / "wrong.nc"
    broken.write_text('void Wrong(UserData self,string key,float value){}\nHeadless.Bind("UserData.SetInt",Wrong);', encoding="utf-8")
    result = run("--host", schema, "--host-impl", broken, "--check", plain)
    require(result.returncode == 1 and "wrong.nc" in result.stderr, "wrong implementation signature rejected: " + result.stderr)
    broken.write_text('Services.Log("too early");int state=5;void Log(Services self,string text){print(state);}Headless.Bind("Services.Log",Log);', encoding="utf-8")
    result = run("--host", schema, "--host-impl", broken, "--check", plain)
    require(result.returncode == 1 and "before its initializer completes" in result.stderr, "mapped calls preserve global initialization ordering: " + result.stderr)
    for registration in ('if(false) Headless.Bind("Services.Log",Log);', 'HeadlessApi api=Headless;api.Bind("Services.Log",Log);'):
        broken.write_text('void Log(Services self,string text){}'+registration, encoding="utf-8")
        result = run("--host", schema, "--host-impl", broken, "--check", plain)
        require(result.returncode == 1 and "standalone Headless.Bind" in result.stderr, "conditional or aliased registrations rejected: " + result.stderr)
    for body in ('sleep(1);', 'Wait();', 'importedCallback();', 'yield;'):
        prefix = 'void Wait(){sleep(1);} fn()->void importedCallback=fn()->void{sleep(1);};'
        broken.write_text(prefix+'void Log(Services self,string text){'+body+'} Headless.Bind("Services.Log",Log);', encoding="utf-8")
        result = run("--host", schema, "--host-impl", broken, "--check", plain)
        require(result.returncode == 1 and "must be synchronous" in result.stderr, "suspending mock rejected: " + result.stderr)
    plain.write_text('import fake;GameObject node=fake.MakeNode();fake.Destroy(node);print(node.Id);', encoding="utf-8")
    result = run(*base, "--file", plain, "--debug")
    require(result.returncode == 1 and "no longer valid" in result.stderr, "deleted fake IDs are validated: " + result.stdout + result.stderr)
    plain.write_text('void A(){int x="bad";float y=false;}\nvoid B(){int z=true;}', encoding="utf-8")
    result = run("--check", plain, "--host", schema)
    require(result.returncode == 1 and result.stderr.count("check.nc:") >= 3, "CLI prints all independent errors: " + result.stderr)
    result = run("--check", plain, "--host", schema, "--max-errors", 2)
    require(result.returncode == 1 and result.stderr.count("check.nc:") == 2, "CLI diagnostic limit: " + result.stderr)
    diagnostics = lsp(schema, plain, 'Services.Log("ok");Services.UserData.SetInt("x",KEY_TEST);')
    require(not diagnostics, "LSP accepts actual host schema and defines: " + repr(diagnostics))
    scene_schema = root / "scene.json"
    scene = json.loads(schema.read_text(encoding="utf-8-sig"))
    ids = {t["name"]: i for i, t in enumerate(scene["types"])}
    resource = scene["types"][ids["Resource"]]
    resource["name"] = "Scene"
    next(m for m in scene["members"] if m["name"] == "Resource")["name"] = "Scene"
    scene["members"].append({"owner": ids["Resource"], "name": "Find", "kind": "method", "event": "",
                             "returnType": ids["GameObject"],
                             "parameters": [ids["string"]],
                             "parameterNames": ["name"]})
    click = next(m for m in scene["members"] if m.get("event") == "OnClick")
    scene["types"].append(dict(scene["types"][click["parameters"][1]], parameters=[ids["string"]]))
    scene["members"].append(dict(click, event="OnText", parameters=[ids["string"], len(scene["types"]) - 1]))
    scene["members"].append(dict(owner=ids["GameObject"], name="Color", kind="property",
                                  type=ids["int"], readable=False, writable=True))
    scene_schema.write_text(json.dumps(scene), encoding="utf-8")
    _, items = lsp(scene_schema, plain, "this.", query=("completion", 5))
    colors = [item for item in items["items"] if item["label"] == "Color"]
    require(len(colors) == 1 and colors[0]["detail"] == "int this.Color (write-only)", "list a write-only property")
    diagnostics, hover = lsp(scene_schema, plain, "this.Color=3;", query=("hover", 6))
    require(not diagnostics and hover and colors[0]["detail"] in hover["contents"]["value"], "write-only hover")
    start = 'this.AddEvent("'
    _, items = lsp(scene_schema, plain, start, query=("completion", len(start)))
    require({i["label"]: i["detail"] for i in items["items"]} ==
            {"OnClick": "fn(int) -> void", "OnText": "fn(string) -> void"}, "event names and callback types")
    prefix = '/* 한😀 */this.AddEvent("'
    pos = len(prefix.encode("utf-16-le")) // 2
    source = prefix + 'OnOld", fn(string s)->void{});'
    _, items = lsp(scene_schema, plain, source, query=("completion", pos + 2))
    edit = next(i["textEdit"] for i in items["items"] if i["label"] == "OnText")
    require(edit == {"range": {"start": {"line": 0, "character": pos}, "end": {"line": 0, "character": pos + 5}},
                     "newText": "OnText"}, "replace the name in UTF-16 coordinates and keep quotes and callback")
    for text in ('Services.Log("', 'this.AddEvent("OnClick", "'):
        _, items = lsp(scene_schema, plain, text, query=("completion", len(text)))
        require(not items["items"], "suppress ordinary strings: " + text)
    for text, name in (("Services.", "Scene"), ("Services.Scene.", "Find"),
                       ('Services.Scene.Find("Tree").', "Name"), ('Services.Scene.Find("Tree").Name.', "trim"),
                       ("void F(){list<int> Services=[];Services.", "append")):
        _, items = lsp(scene_schema, plain, text, query=("completion", len(text)))
        require(name in {i["label"] for i in items["items"]}, text + name)
    text = "Services.Scene.Find("
    _, info = lsp(scene_schema, plain, text, query=("signatureHelp", len(text)))
    require(info and info["signatures"][0]["label"] == "GameObject Services.Scene.Find(string name)", "host signature")
    for event, kind in (("OnText", "string"), ("OnClick", "int")):
        start = f'this.AddEvent("{event}", '
        label = f"void this.AddEvent(string eventName, fn({kind}) -> void callback)"
        _, info = lsp(scene_schema, plain, start, query=("signatureHelp", len(start)))
        require(info and info["activeParameter"] == 1 and info["signatures"][0]["label"] == label,
                f"event signature for {event}: {info}")
        source = start + f"fn({kind} value)->void{{}});"
        diagnostics, hover = lsp(scene_schema, plain, source, query=("hover", source.index("AddEvent") + 1))
        require(not diagnostics and hover and label in hover["contents"]["value"],
                f"event hover agrees with compiler for {event}: {diagnostics} {hover}")
    enum_schema = root / "enum.json"
    document = json.loads(schema.read_text(encoding="utf-8-sig"))
    document["version"] = max(3, document["version"])
    document.setdefault("enums", []).append({"name": "Mode", "members": [
        {"name": "Off", "value": 0}, {"name": "On", "value": 1}, {"name": "Turbo", "value": 10}]})
    enum_schema.write_text(json.dumps(document), encoding="utf-8")
    enum_text = ("int Use(Mode m,int k){return int(m)+k;} Mode Pick(int k){return Mode(k);} "
                 "Mode cur=Mode.On; int n=Use(cur,1); Mode v=Pick(1); Mode w=Mode(10); ")
    for name, label in (("Use", "int Use(Mode m, int k)"), ("Pick", "Mode Pick(int k)"), ("Mode", "Mode Mode(int value)")):
        start = enum_text.rindex(name + "(")
        diagnostics, help_info = lsp(enum_schema, plain, enum_text, query=("signatureHelp", start + len(name) + 1))
        require(not diagnostics and help_info and help_info["signatures"][0]["label"] == label,
                f"host enum signature {name}: {diagnostics} {help_info}")
        if name != "Mode":
            _, hover = lsp(enum_schema, plain, enum_text, query=("hover", start))
            require(hover and label in hover["contents"]["value"], f"host enum hover {name}: {hover}")
    _, completion = lsp(enum_schema, plain, enum_text, query=("completion", len(enum_text)))
    require({"Use", "Pick", "cur"} <= {item["label"] for item in completion["items"]}, "host enum declarations")
    default_text = 'Services.UserData.GetInt("absent");'
    default_diagnostics, signature = lsp(schema, plain, default_text, query=("signatureHelp", default_text.index('"absent"')))
    require(not default_diagnostics, "LSP accepts omitted host default")
    require(signature and "= 7" in signature["signatures"][0]["label"], "LSP shows nested host default: " + repr(signature))
    diagnostics = lsp(schema, plain, 'Services.Log(3);\nServices.UserData.SetInt("x",false);')
    diagnostics_with_impl = lsp(schema, plain, 'Services.Log("ok");', impl)
    require(not diagnostics_with_impl, "LSP imports and validates the host implementation: " + repr(diagnostics_with_impl))
    diagnostics_with_impl = lsp(schema, plain, 'print(1);', broken)
    require(diagnostics_with_impl and any("must be synchronous" in item["message"] for item in diagnostics_with_impl), "LSP reports errors in the implementation module: " + repr(diagnostics_with_impl))
    require(len(diagnostics) == 2, "LSP publishes multiple host type errors: " + repr(diagnostics))

    (root / "private_state.nc").write_text(
        "int value=2;const int LIMIT=5;struct Hidden{int n;};int Read(){return value;}", encoding="utf-8-sig")
    private_app = root / "private_app.nc"
    private_app.write_text('import private_state as s;\ns.Hidden h=s.Hidden(s.LIMIT);s.value=8;'
                           'if(s.Read()!=8||h.n!=5){int z=0;print(1/z);}Services.Log("ENTRY_PRIVATE_OK");', encoding="utf-8-sig")
    for mode in ("--file", "--check"):
        result = run(*base, mode, private_app)
        require(result.returncode == 1 and "module member is not public: Hidden" in result.stderr,
                "application defaults to private: " + result.stdout + result.stderr)
        result = run(*base, mode, private_app, "--entry-private-access")
        require(result.returncode == 0 and (mode == "--check" or "ENTRY_PRIVATE_OK" in result.stdout),
                "only the entry has private access with a host implementation: " + result.stdout + result.stderr)
    impl.write_text(implementation + '\nimport private_state as s;\nint Leak(){return s.value;}', encoding="utf-8-sig")
    result = run(*base, "--entry-private-access", "--check", private_app)
    require(result.returncode == 1 and "not public: value" in result.stderr and "fake.nc:" in result.stderr,
            "fake host module has no entry privilege: " + result.stdout + result.stderr)

print(f"NeoCore headless CLI: {checks} checks passed")
