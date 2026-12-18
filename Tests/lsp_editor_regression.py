"""Check cursor-sensitive LSP editor results over the console protocol."""
from pathlib import Path
import sys
import tempfile

from debug_adapter_regression import Session


def request(client, method, params):
    client.raw({"jsonrpc": "2.0", "id": 1, "method": method, "params": params})
    return client.wait(lambda message: message.get("id") == 1)["result"]


def open_source(client, uri, source):
    client.raw({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
        "textDocument": {"uri": uri, "languageId": "neocore", "version": 1, "text": source}}})


def at(client, uri, method, source, marker, within):
    offset = source.index(marker) + marker.index(within)
    prefix = source[:offset].split("\n")
    position = {"line": len(prefix) - 1, "character": len(prefix[-1].encode("utf-16-le")) // 2}
    return request(client, "textDocument/" + method, {"textDocument": {"uri": uri}, "position": position})


def check_scopes(client, uri):
    source = """int item=1;
void First(bool param){
 int outer=item;
 {string item="inner"; print(item);}
 {float other=0.0; print(other);}
 print(item);
 print(param);
}
void Second(string param){print(param);}
print(item);
"""
    open_source(client, uri, source)
    for marker, word, expected in (
        ('"inner"; print(item)', "item", "string item"),
        (' print(item);\n print(param);', "item", "int item"),
        ("void First(bool param)", "param", "bool param"),
        (" print(param);\n}", "param", "bool param"),
        ("{print(param);}", "param", "string param"),
        ("}\nprint(item);", "item", "int item"),
    ):
        result = at(client, uri, "hover", source, marker, word)
        assert result and expected in result["contents"]["value"], (marker, result)


def check_unfinished_scope(client, uri):
    prefix = 'void F(){int tally=1; {string tally="inner"; print(tally);} print(tally);'
    for suffix in ("", " print(tally", ' print("unfinished'):
        source = prefix + suffix
        client.raw({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
            "textDocument": {"uri": uri}, "contentChanges": [{"text": source}]}})
        for marker, expected in (('"inner"; print(tally)', "string tally"), ("} print(tally)", "int tally")):
            result = at(client, uri, "hover", source, marker, "tally")
            assert result and expected in result["contents"]["value"], (source, marker, result)
    # 편집용 복원은 실제 컴파일 진단을 바꾸지 않는다.
    client.raw({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
        "textDocument": {"uri": uri}, "contentChanges": [{"text": prefix}]}})
    message = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                          m["params"]["uri"] == uri and m["params"]["diagnostics"])
    assert any("unclosed delimiter" in d["message"] for d in message["params"]["diagnostics"]), message


def check_discarded_branches(client, uri):
    # 버린 if 문에 이어진 else 가지는 새 문장으로 읽지 않는다. 한계를 넘은 연쇄 하나에 진단 하나만 나오고,
    # 그 뒤 문장의 진단과 선언 조회는 그대로다.
    source = ("void Check(bool flag){\nif (flag) {}\n" + "else if (flag) {}\n" * 300 +
              "else {}\nint wrong = false;\nint after = 1;\nprint(after);\n}")
    open_source(client, uri, source)
    message = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                          m["params"]["uri"] == uri and m["params"]["diagnostics"])
    errors = sorted(message["params"]["diagnostics"], key=lambda error: error["range"]["start"]["line"])
    assert [error["range"]["start"]["line"] for error in errors] == [258, 303], errors
    assert "else-if chain exceeds compiler limit" in errors[0]["message"], errors
    assert "cannot convert" in errors[1]["message"], errors
    result = at(client, uri, "hover", source, "print(after)", "after")
    assert result and "int after" in result["contents"]["value"], result


def check_unknown_types(client, uri):
    # 호스트 타입이나 다른 모듈의 alias.Type 은 문서 하나만 읽는 조회에 등록돼 있지 않다.
    # 그런 타입을 쓰는 함수 안에서도 매개변수와 지역 변수의 타입이 표시되어야 한다.
    # 각 본문에 실제 구문 오류를 넣어 호버가 진단 한도 뒤의 선언까지 읽는지도 확인한다.
    functions = "".join("void Skip%d(Widget w%d){int missing = ;}\n" % (index, index) for index in range(120))
    source = functions + """int Area(shapes.Shape s, list<Widget> xs, int scale){
 Widget made = xs[0];
 int local = scale * 2;
 return local + xs.len();
}
"""
    open_source(client, uri, source)
    # 조회가 타입 이름을 받아들여도 컴파일 진단은 그대로 모르는 타입을 보고한다.
    message = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                          m["params"]["uri"] == uri and m["params"]["diagnostics"])
    assert any("unknown type" in d["message"] for d in message["params"]["diagnostics"]), message
    for marker, word, expected in (
        (" int local = scale * 2;", "scale", "int scale"),
        (" return local", "local", "int local"),
        ("local + xs.len()", "xs", "list<Widget> xs"),
        (" Widget made = xs[0];", "made", "Widget made"),
        ("Shape s, list<Widget>", "s, list", "shapes.Shape s"),
    ):
        result = at(client, uri, "hover", source, marker, word)
        assert result and expected in result["contents"]["value"], (marker, result)


def check_hover_tokens(client, uri):
    source = """import math;
// math.pow(2,3)
string one = 'math.pow(2,3)';
string two = "math.pow(2,3)";
/* across
 math.pow(2,3) */
float result = math.pow(2,3);
"""
    open_source(client, uri, source)
    for marker in ("// math.pow", "'math.pow", '"math.pow', " math.pow(2,3) */"):
        assert at(client, uri, "hover", source, marker, "pow") is None, marker
    assert "math.pow" in at(client, uri, "hover", source, "= math.pow", "pow")["contents"]["value"]


def check_signature_context(client, uri):
    source = """import math;
int Pair(int a, int b){return a+b;}
int Apply(fn()->list<int> cb, int index){return cb()[index];}
print(Pair(1, (1 + 2)));
print(Pair /* comment () */ (3,4));
print(math.
 pow(2.0,3.0));
print(Apply(fn()->list<int>{return [7];}, 0));
"""
    open_source(client, uri, source)
    for marker, word, label in (("1 + 2", "2", "int Pair("), ("3,4", "4", "int Pair("),
                                ("2.0,3.0", "3.0", "float math.pow("),
                                ("}, 0));", "0", "int Apply(fn()->list<int> cb")):
        result = at(client, uri, "signatureHelp", source, marker, word)
        assert result and result["activeParameter"] == 1 and label in result["signatures"][0]["label"], (marker, result)


def check_scalar_conversions(client, uri):
    # 옛 호출은 위치와 교체 방법을 알리고, 서명 도움말은 타입 이름만 제공한다.
    source = "print(int(1.25), float(7));\nprint(string(2));\nstring text=tostring(3);"
    open_source(client, uri, source)
    message = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == uri)
    errors = message["params"]["diagnostics"]
    assert len(errors) == 1 and errors[0]["range"]["start"] == {"line": 2, "character": 12}, errors
    assert "tostring" in errors[0]["message"] and "'string'" in errors[0]["message"], errors
    for name, argument in (("int", "1.25"), ("float", "7"), ("string", "2")):
        result = at(client, uri, "signatureHelp", source, f"{name}({argument})", argument)
        assert result and result["signatures"][0]["label"].startswith(f"{name} {name}("), result
        assert ("enum" in result["signatures"][0]["label"]) == (name != "float"), result
    assert at(client, uri, "signatureHelp", source, "tostring(3)", "3") is None
    items = at(client, uri, "completion", source, "int(1.25)", "int")["items"]
    labels = [item["label"] for item in items]
    for name in ("int", "float", "string"):
        assert labels.count(name) == 1 and "to" + name not in labels, labels


def check_enum_hints(client, root):
    # 현재 문서와 직접 가져온 모듈의 항목만 제안한다. 같은 모듈을 가리키는 두 별칭은 모두 유효하다.
    (root / "fleet.nc").write_text("public enum Mode{Idle,Moving=3};enum Hidden{Off};", encoding="utf-8")
    uri = (root / "modes.nc").as_uri()
    source = """import fleet as a;
import fleet as b;
enum Local{Ready,Running};
Local Route(a.Mode state){return state==b.Mode.Moving?Local.Running:Local.Ready;}
a.Mode mode=b.Mode(3);
Local result=Route(mode);
"""
    open_source(client, uri, source)
    message = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == uri)
    assert not message["params"]["diagnostics"], message
    for marker, word, expected in (("b.Mode.Moving", "Moving", "b.Mode.Moving"),
                                   ("Local.Running", "Running", "Local.Running"),
                                   ("Route(mode)", "mode", "a.Mode mode"),
                                   ("Local result", "Local", "enum Local")):
        result = at(client, uri, "hover", source, marker, word)
        assert result and expected in result["contents"]["value"], (marker, result)
    for marker, argument, expected in (("b.Mode(3)", "3", "b.Mode b.Mode(int value)"),
                                       ("Route(mode)", "mode", "Local Route(a.Mode state)")):
        result = at(client, uri, "signatureHelp", source, marker, argument)
        assert result and result["signatures"][0]["label"] == expected, (marker, result)
    for marker, word, expected in (("a.Mode state", "Mode", {"Mode": 13}),
                                   ("b.Mode.Moving", "Moving", {"Idle": 20, "Moving": 20}),
                                   ("Local.Running", "Running", {"Ready": 20, "Running": 20})):
        result = at(client, uri, "completion", source, marker, word)
        assert {item["label"]: item["kind"] for item in result["items"]} == expected, (marker, result)


def check_shared_module_read(client, root):
    if sys.platform != "win32":
        return
    # 삭제 예약된 파일을 쓰기용으로 연 채로 가져온다. 읽는 쪽이 쓰기와 삭제를 모두 공유해야 한다.
    uri = (root / "editing.nc").as_uri()
    with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", dir=root, prefix="saving_", suffix=".nc") as module:
        module.write("public int Read(){return 7;}")
        module.flush()
        name = Path(module.name).stem
        open_source(client, uri, f"import {name}; int value={name}.Read(); print(value);")
        message = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                              m["params"]["uri"] == uri)
        assert not message["params"]["diagnostics"], message
        client.raw({"jsonrpc": "2.0", "method": "textDocument/didClose", "params": {"textDocument": {"uri": uri}}})


def check_hover_formats(exe, root):
    uri = (root / "format.nc").as_uri()
    source = "import math; float speed = math.sqrt(4.0); print(speed);"
    for formats in (["plaintext"], ["plaintext", "markdown"], ["markdown", "plaintext"]):
        client = Session(exe, "--lsp", root)
        try:
            request(client, "initialize", {"capabilities": {"textDocument": {"hover": {"contentFormat": formats}}}})
            open_source(client, uri, source)
            for marker, word, text in (("print(speed)", "speed", "float speed"), ("math.sqrt", "sqrt", "float math.sqrt")):
                result = at(client, uri, "hover", source, marker, word)["contents"]
                assert result["kind"] == formats[0] and text in result["value"], result
                assert ("```" in result["value"]) == (formats[0] == "markdown"), result
            request(client, "shutdown", {})
            client.raw({"jsonrpc": "2.0", "method": "exit"})
            client.exit_cleanly()
        finally:
            client.close()


def main(exe):
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        check_hover_formats(exe, root)
        client = Session(exe, "--lsp", root)
        try:
            request(client, "initialize", {"capabilities": {}})
            check_scopes(client, (root / "scopes.nc").as_uri())
            check_unfinished_scope(client, (root / "scopes.nc").as_uri())
            check_discarded_branches(client, (root / "branches.nc").as_uri())
            check_unknown_types(client, (root / "unknown.nc").as_uri())
            check_hover_tokens(client, (root / "tokens.nc").as_uri())
            check_signature_context(client, (root / "calls.nc").as_uri())
            check_scalar_conversions(client, (root / "conversions.nc").as_uri())
            check_enum_hints(client, root)
            check_shared_module_read(client, root)
            request(client, "shutdown", {})
            client.raw({"jsonrpc": "2.0", "method": "exit"})
            client.exit_cleanly()
        finally:
            client.close()


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
