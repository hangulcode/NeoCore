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


def change_source(client, uri, source):
    client.raw({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
        "textDocument": {"uri": uri}, "contentChanges": [{"text": source}]}})


def after(client, uri, method, source, marker):
    offset = source.index(marker) + len(marker)
    return at_offset(client, uri, method, source, offset)


def at(client, uri, method, source, marker, within):
    return at_offset(client, uri, method, source, source.index(marker) + marker.index(within))


def at_offset(client, uri, method, source, offset):
    prefix = source[:offset].split("\n")
    position = {"line": len(prefix) - 1, "character": len(prefix[-1].encode("utf-16-le")) // 2}
    return request(client, "textDocument/" + method, {"textDocument": {"uri": uri}, "position": position})


def check_library_path(exe, root):
    folder = root / "Selected Lib"
    folder.mkdir()
    module = folder / "onlyhere.nc"
    entry = (root / "use_lib.nc").as_uri()
    source = "import onlyhere;\nprint(onlyhere.Read());"
    (root / module.name).write_text("public int Wrong(){return 0;}", encoding="utf-8")
    client = Session(exe, "--lsp", root, ["--lib-path", folder.name, "--preserve-path-case"])
    try:
        request(client, "initialize", {})
        open_source(client, entry, source)
        def diagnostics():
            return client.wait(lambda msg: msg.get("method") == "textDocument/publishDiagnostics"
                               and msg["params"]["uri"] == entry)["params"]["diagnostics"]
        errors = diagnostics()
        assert len(errors) == 1 and "module not found: onlyhere" in errors[0]["message"], errors
        # 지정한 폴더에 아직 저장하지 않은 모듈을 열면 진단과 정의 이동에 같은 문서를 쓴다.
        open_source(client, module.as_uri(), "public int Read(){return 42;}")
        assert diagnostics() == []
        result = at(client, entry, "definition", source, "onlyhere.Read", "Read")
        assert result and result["uri"] == module.as_uri(), result
        request(client, "shutdown", {})
        client.raw({"jsonrpc": "2.0", "method": "exit"})
        client.exit_cleanly()
    finally:
        client.close()


def check_preserved_paths(exe, root):
    # 기본 NTFS에서도 편집 중인 두 모듈은 파일 시스템과 독립적으로 구분할 수 있다.
    folder = root / "MixedCase"
    folder.mkdir()
    entry = (folder / "Main.nc").as_uri()
    lower, upper = [(folder / name).as_uri() for name in ("wallet.nc", "Wallet.nc")]
    disk = folder / "DiskModule.nc"
    disk.write_text("public int Third(){return 3;}", encoding="utf-8")
    source = ("import wallet as a;\nimport Wallet as b;\nimport DiskModule as d;\n"
              "print(a.First());\nprint(b.Second());\nprint(d.Third());\n")
    client = Session(exe, "--lsp", root, ["--preserve-path-case"])
    try:
        request(client, "initialize", {})
        open_source(client, lower, "public int First(){return 1;}")
        open_source(client, upper, "public int Second(){return 2;}")
        open_source(client, entry, source)
        for name, uri in (("First", lower), ("Second", upper), ("Third", disk.as_uri())):
            location = at(client, entry, "definition", source, name, name)
            assert location and location["uri"] == uri, (name, location, uri)
        request(client, "shutdown", {})
        client.raw({"jsonrpc": "2.0", "method": "exit"})
        client.exit_cleanly()
    finally:
        client.close()


def check_navigation(exe, root):
    uri = (root / "outline.nc").as_uri()
    module = root / "shapes.nc"
    source = """import shapes as s;
/* 한😀 */ public struct Row {int id; string name;};
enum Color {Red, Blue};
const int Limit=4;
int id=5;
Row row;
int Read(Row input){
  int id=input.id;
  return id+Limit;
}
print(Read(row));
print(Color.Blue);
print(s.Make().id);
print(s.Shade.Dark);
print(s.Total);
s.Row result;
print(result.id);
print("Read"); // Read
""".replace("\n", "\r\n")
    library = ('public struct Row {string id;};\rpublic enum Shade {Light,Dark};\r'
               '/* 😀 */ public Row Make(){return Row();}\rpublic int Total=1;\rint Hidden;')
    module.write_bytes(library.encode("utf-8-sig"))

    def position(text, offset):
        lines = text[:offset].replace("\r\n", "\n").replace("\r", "\n").split("\n")
        return {"line": len(lines) - 1, "character": len(lines[-1].encode("utf-16-le")) // 2}

    def check(marker, name, declaration, origin=source):
        result = at(client, uri, "definition", source, marker, name)
        start = origin.index(declaration) + declaration.rindex(name)
        assert result and result["uri"].endswith("/outline.nc" if origin == source else "/shapes.nc"), result
        assert result["range"] == {"start": position(origin, start), "end": position(origin, start + len(name))}, (marker, result)
        return result

    def symbols(version=1):
        return request(client, "textDocument/documentSymbol", {"textDocument": {"uri": uri, "version": version}})

    client = Session(exe, "--lsp", root)
    try:
        caps = request(client, "initialize", {"capabilities": {"textDocument": {
            "documentSymbol": {"hierarchicalDocumentSymbolSupport": True}}}})["capabilities"]
        assert caps["definitionProvider"] and caps["documentSymbolProvider"]
        assert {".", '"', "'"}.issubset(caps["completionProvider"]["triggerCharacters"])
        assert not caps.get("referencesProvider") and not caps.get("renameProvider")
        open_source(client, uri, source)
        outline = symbols()
        assert [(s["name"], s["kind"]) for s in outline] == [
            ("Row", 23), ("Color", 10), ("Limit", 14), ("id", 13), ("row", 13), ("Read", 12), ("result", 13)], outline
        assert [(s["name"], s["kind"]) for s in outline[0]["children"]] == [("id", 8), ("name", 8)]
        assert [s["kind"] for s in outline[1]["children"]] == [22, 22]
        assert outline[0]["range"]["start"] == position(source, source.index("public struct"))
        assert outline[5]["range"]["end"] == position(source, source.index("\r\nprint(Read"))
        assert outline[0]["selectionRange"] == check("Row input", "Row", "struct Row")["range"]
        assert outline[0]["children"][0]["selectionRange"] == check("input.id", "id", "Row {int id")["range"]
        assert outline[1]["children"][1]["selectionRange"] == check("Color.Blue", "Blue", "Red, Blue")["range"]
        check("print(Read", "Read", "int Read")
        check("return id", "id", "int id=input")
        check("id+Limit", "Limit", "int Limit")
        alias = at(client, uri, "definition", source, "s.Make", "s")
        assert alias["uri"].endswith("/shapes.nc") and alias["range"] == {"start": position(library, 0), "end": position(library, 0)}
        check("s.Make", "Make", "Row Make", library)
        check("s.Make().id", "id", "string id", library)
        check("s.Shade.Dark", "Dark", "Light,Dark", library)
        check("s.Total", "Total", "int Total", library)
        check("s.Row", "Row", "struct Row", library)
        check("result.id", "id", "string id", library)
        for marker, word in (('"Read"', "Read"), ("// Read", "Read"), ("print(Read", "print")):
            assert at(client, uri, "definition", source, marker, word) is None
        assert not symbols(version=0)
        assert request(client, "textDocument/definition", {"textDocument": {"uri": uri, "version": 0},
                       "position": position(source, source.index("Read"))}) is None

        # 공개 서명이 같아도 열린 문서에서 위치만 달라질 수 있다. 닫으면 BOM이 있는 디스크 원본을 다시 읽는다.
        overlay = "// unsaved\n" + library
        open_source(client, module.as_uri(), overlay)
        assert check("s.Make", "Make", "Row Make", overlay)["uri"] == module.as_uri()
        overlay = "\n\n" + overlay
        change_source(client, module.as_uri(), overlay)
        check("result.id", "id", "string id", overlay)
        client.raw({"jsonrpc": "2.0", "method": "textDocument/didClose", "params": {"textDocument": {"uri": module.as_uri()}}})
        check("s.Make", "Make", "Row Make", library)
        invalid = source + "print(s.Hidden); print(unknown.id); print(row.Read); print(s.Row.id);"
        change_source(client, uri, invalid)
        for marker, word in (("s.Hidden", "Hidden"), ("unknown.id", "id"), ("row.Read", "Read"), ("s.Row.id", "id")):
            assert at(client, uri, "definition", invalid, marker, word) is None, marker
        change_source(client, uri, "")
        assert symbols(3) == []
        request(client, "shutdown", {})
        client.raw({"jsonrpc": "2.0", "method": "exit"})
        client.exit_cleanly()
    finally:
        client.close()


def check_flat_symbols(client, root):
    uri = (root / "flat.nc").as_uri()
    open_source(client, uri, "struct S{int x;};\rint y;")
    result = request(client, "textDocument/documentSymbol", {"textDocument": {"uri": uri}})
    assert [s["name"] for s in result] == ["S", "x", "y"], result
    assert result[1]["containerName"] == "S" and result[1]["location"]["uri"] == uri
    assert result[2]["location"]["range"]["start"] == {"line": 1, "character": 4}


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
        change_source(client, uri, source)
        for marker, expected in (('"inner"; print(tally)', "string tally"), ("} print(tally)", "int tally")):
            result = at(client, uri, "hover", source, marker, "tally")
            assert result and expected in result["contents"]["value"], (source, marker, result)
    # 편집용 복원은 실제 컴파일 진단을 바꾸지 않는다.
    change_source(client, uri, prefix)
    message = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                          m["params"]["uri"] == uri and m["params"]["diagnostics"])
    assert any("unclosed delimiter" in d["message"] for d in message["params"]["diagnostics"]), message


def check_incomplete_return(client, uri):
    def errors():
        message = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                              m["params"]["uri"] == uri)
        return [(d["range"]["start"]["line"], d["message"]) for d in message["params"]["diagnostics"]]

    source = "int Add(int a, int b)\n{\n    return a + ;\n}\n"
    open_source(client, uri, source)
    assert errors() == [(2, "expected an expression")]
    change_source(client, uri, source.replace("a + ;", "a + b;"))
    assert errors() == []
    change_source(client, uri, "int Add(int a, int b) {}")
    assert errors() == [(0, "not all paths return a value")]
    change_source(client, uri, "fn(int)->int grade = fn(int score)->int {\n    return score + ;\n};")
    assert errors() == [(1, "expected an expression")]


def check_module_encoding(client, root):
    # 디스크의 모듈만 잘못된 바이트를 가진다. 앞의 한글과 이모지는 UTF-16 세 칸이다.
    for name, invalid, reason in [("encbad", b"\xff", "invalid UTF-8"), ("encnul", b"\0", "NUL character")]:
        module = root / (name + ".nc")
        module.write_bytes(b'\xef\xbb\xbf// module\r\npublic string Read(){\r\n return "' +
                           "\uac00\U0001f680".encode("utf-8") + invalid + b'";\r\n}')
        open_source(client, (root / (name + "owner.nc")).as_uri(), f"import {name}; print({name}.Read());")
        message = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                              m["params"]["uri"].lower() == module.as_uri().lower() and m["params"]["diagnostics"])
        errors = message["params"]["diagnostics"]
        assert len(errors) == 1 and reason in errors[0]["message"], errors
        assert errors[0]["range"]["start"] == {"line": 2, "character": 12}, errors

    uri = (root / "commentnul.nc").as_uri()
    open_source(client, uri, "int x=1; // a\0 x=2;\nprint(x);")
    message = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == uri)
    errors = message["params"]["diagnostics"]
    assert len(errors) == 1 and "NUL character" in errors[0]["message"], errors
    assert errors[0]["range"]["start"] == {"line": 0, "character": 13}, errors


def check_unicode_escapes(client, uri):
    def errors():
        message = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                              m["params"]["uri"] == uri)
        return [(d["range"]["start"], d["message"]) for d in message["params"]["diagnostics"]]

    source = 'fn()->string f = fn()->string {\n  return "ab\\u12";\n};\nprint(f());'
    open_source(client, uri, source)
    assert errors() == [({"line": 1, "character": 9}, "incomplete Unicode escape in string literal")]
    change_source(client, uri, source.replace("\\u12", "\\u1234"))
    assert errors() == []
    change_source(client, uri, 'void Run(){\n    string x="\\u0000";\n    print(x);\n    print(missing);\n}')
    assert errors() == [
        ({"line": 1, "character": 13}, "NUL escape in string literal"),
        ({"line": 3, "character": 10}, "unknown variable 'missing'"),
    ]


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

    # 반환 타입의 쉼표가 여러 개여도 다음 인자는 index이고 마지막 인자는 extra다.
    for result_type, value in (("map<int,int>", "{0:7}"), ("list<map<int,int>>", "[{0:7}]"),
                               ("map<int,map<int,int>>", "{0:{1:7}}")):
        decl = f"int Apply(fn()->{result_type} cb,int index,int extra){{cb();return index+extra;}}\n"
        call = decl + f"print(Apply(fn()->{result_type}{{return {value};}}"
        for before, rest, expected in ((call + ", ", "0, 2));", 1), (call + ", 0, ", "2));", 2)):
            for tail in ("", "));", rest):
                source = before + tail
                change_source(client, uri, source)
                result = at_offset(client, uri, "signatureHelp", source, len(before))
                assert result and result["activeParameter"] == expected, (source, result)
                assert result["signatures"][0]["label"].startswith("int Apply("), result


def check_reserved_names(client, uri):
    words = ("is", "as", "out")
    source = "".join("int " + word + "=1;\n" for word in words)
    open_source(client, uri, source)
    message = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == uri)
    errors = sorted(message["params"]["diagnostics"], key=lambda error: error["range"]["start"]["line"])
    assert len(errors) == len(words), errors
    for index, word in enumerate(words):
        assert errors[index]["range"]["start"] == {"line": index, "character": 4}, errors
        assert f"'{word}' is reserved" in errors[index]["message"], errors
    change_source(client, uri, "int index=1; int alias=2; int output=3;")
    cleared = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == uri)
    assert not cleared["params"]["diagnostics"], cleared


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


def check_partial_enums(client, root):
    (root / "palette.nc").write_text("public enum Ink{Black,White};enum Private{Hidden};", encoding="utf-8")
    uri = (root / "partial.nc").as_uri()
    open_source(client, uri, "enum Color{Old};")
    prefix = "import palette as p;\nenum Color{Red,Green=5,Blue};\nColor c0=Color.Red;\nColor Pick(int n){return Color(n);}\n"
    for suffix in ("print(Color.", "Color c=Color(", "void Later(){", "import missing;"):
        source = prefix + suffix
        change_source(client, uri, source)
        message = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                              m["params"]["uri"] == uri and m["params"]["diagnostics"])
        errors = message["params"]["diagnostics"]
        if suffix != "import missing;":
            assert any("unclosed delimiter" in d["message"] for d in errors), errors
        marker = "print(Color." if suffix.endswith(".") else "c0=Color."
        items = after(client, uri, "completion", source, marker)["items"]
        assert {item["label"] for item in items} == {"Red", "Green", "Blue"}, (suffix, items)
        result = at(client, uri, "hover", source, "Color Pick", "Color")
        assert result and "enum Color" in result["contents"]["value"], (suffix, result)
        result = after(client, uri, "signatureHelp", source, "c=Color(" if suffix.endswith("(") else "return Color(")
        assert result and result["signatures"][0]["label"] == "Color Color(int value)", (suffix, result)
    for suffix, reason in (('string s="', "unterminated string"), ("/*", "unterminated block comment"),
                           ("int x=];", "unmatched delimiter")):
        source = prefix + "p.Ink ink=p.Ink.White;\n" + suffix
        change_source(client, uri, source)
        message = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                              m["params"]["uri"] == uri and m["params"]["diagnostics"])
        assert any(reason in item["message"] for item in message["params"]["diagnostics"]), message
        for marker, expected in (("c0=Color.", {"Red", "Green", "Blue"}), ("p.Ink.", {"Black", "White"})):
            items = after(client, uri, "completion", source, marker)["items"]
            assert {item["label"] for item in items} == expected, (suffix, marker, items)
        assert "enum Color" in at(client, uri, "hover", source, "Color Pick", "Color")["contents"]["value"]
        assert after(client, uri, "signatureHelp", source, "return Color(")["signatures"][0]["label"] == "Color Color(int value)"
    source = prefix + "list<p.Ink> colors=[];colors."
    change_source(client, uri, source)
    assert "contains" in {item["label"] for item in after(client, uri, "completion", source, "colors.")["items"]}
    for suffix in ("print(p.Ink.", "p.Ink i=p.Ink.White;\nimport missing;"):
        source = prefix + suffix
        change_source(client, uri, source)
        items = after(client, uri, "completion", source, "p.Ink.")["items"]
        assert {item["label"] for item in items} == {"Black", "White"}, items


def check_method_scopes(client, uri):
    source = """void A(list<int> v){v.remove(0);}
void B(map<string,int> v){
 v.remove("before");
 {list<int> v=[1]; v.remove(1);}
 v.remove("after");
}
void C(){map<string,int> v={}; v.remove("""
    open_source(client, uri, source)
    for arg, owner, param, present, absent in (
        ("0", "list", "int index", "append", "keys"),
        ('"before"', "map", "string key", "keys", "append"),
        ("1", "list", "int index", "append", "keys"),
        ('"after"', "map", "string key", "keys", "append"),
        ("", "map", "string key", "keys", "append"),
    ):
        marker = "v.remove(" + arg if arg else "v={}; v.remove("
        offset = source.index(marker) + marker.index("remove")
        items = at_offset(client, uri, "completion", source, offset)["items"]
        labels = {item["label"] for item in items}
        assert present in labels and absent not in labels, (marker, labels)
        result = at_offset(client, uri, "signatureHelp", source, offset + len("remove("))
        hover = at_offset(client, uri, "hover", source, offset)
        expected = f"{owner}.remove({param})"
        assert result and expected in result["signatures"][0]["label"], (marker, result)
        assert hover and expected in hover["contents"]["value"], (marker, hover)

    start = "void Last(map<string,int> v){v."
    for suffix in ("", 'remove("part,', 'remove("part,more");}'):
        text = start + suffix
        change_source(client, uri, text)
        if not suffix:
            labels = {item["label"] for item in after(client, uri, "completion", text, start)["items"]}
            assert "keys" in labels and "append" not in labels, labels
        else:
            result = after(client, uri, "signatureHelp", text, 'remove("part,')
            assert result and result["activeParameter"] == 0, result
            assert "map.remove(string key)" in result["signatures"][0]["label"], result


def check_member_tokens(client, uri):
    open_source(client, uri, "")
    for prefix in ('list<int> v=[1];print("x"..v.', 'list/*note*/<int> v=[1];print(v.',
                   'list<int> v=[1];print(v /*dot*/ . /*name*/ ', 'list<int> v=[1];print(v .\n '):
        source = prefix + "remove(0));"
        change_source(client, uri, source)
        labels = {item["label"] for item in at_offset(client, uri, "completion", source, len(prefix))["items"]}
        assert "append" in labels and "print" not in labels, (source, labels)
        hover = at_offset(client, uri, "hover", source, len(prefix) + 1)
        signature = after(client, uri, "signatureHelp", source, "remove(")
        assert "list.remove(int index)" in hover["contents"]["value"], hover
        assert "list.remove(int index)" in signature["signatures"][0]["label"], signature
    for prefix, method, forbidden in (
        ("import coroutine;coroutine<fn()->void> task=null;task.", "resume", {"create", "resume", "close", "status"}),
        ("list<list<int>> v=[];v.", "find", {"find", "contains"}),
        ("list<map<string,int>> v=[];v.", "contains", {"find", "contains"}),
        ("struct Row{int id;};list<Row> rows=[];rows.", "contains", {"find", "contains", "sort"}),
        ("struct Row{int id;};list<Row> rows=[];rows.clone().", "find", {"find", "contains", "sort"}),
        ("struct Row{int id;};map<string,Row> rows={};rows.", "sort", {"sort"}),
    ):
        source = prefix + method + "();"
        change_source(client, uri, source)
        labels = {item["label"] for item in at_offset(client, uri, "completion", source, len(prefix))["items"]}
        assert labels.isdisjoint(forbidden), labels
        if method != "resume":
            assert ("keys" if method == "sort" else "append") in labels, labels
        assert at_offset(client, uri, "hover", source, len(prefix) + 1) is None, source
        assert after(client, uri, "signatureHelp", source, method + "(") is None, source
    source = "import coroutine;coroutine<fn()->void> task=null;coroutine.resume(task);"
    change_source(client, uri, source)
    assert "coroutine.resume" in after(client, uri, "signatureHelp", source, "resume(")["signatures"][0]["label"]


def check_chained_receivers(client, uri):
    open_source(client, uri, "")
    for prefix in ('list<int> a=[]; a.concat(a).', 'list<string> words=["a"]; words[0].'):
        for partial in ("", "l", "le"):
            for tail in ("", ";", "\n}", "\n int next=1;\n}", "\n ++n;\n}", "\n --n;\n}", "\n {print(1);}\n}",
                         "\n if(true){}\n}", "\n return;\n}", "\n for(int i in 0,2){}\n}", "\n print(1);\n}", "\n F();\n}"):
                before = ("void F(){ " if tail.endswith("}") else "") + prefix + partial
                source = before + tail
                change_source(client, uri, source)
                items = at_offset(client, uri, "completion", source, len(before))["items"]
                labels = {item["label"] for item in items}
                assert "len" in labels and "int" not in labels, (source, labels)
                assert all(label.startswith(partial) for label in labels), (source, labels)

    for expr, name, index in (("words[0].sub(1, ", "string.sub(", 1),
                              ('words[0].find("a", ', "string.find(", 1),
                              ("m.keys().append(", "list.append(", 0)):
        before = 'void F(list<string> words, map<string,string> m){\n' + expr
        for tail in ("\nif(true){}\n}", "\nwhile(false){}\n}", "\nreturn;\n}", "\nprint(1);\n}"):
            source = before + tail
            change_source(client, uri, source)
            result = at_offset(client, uri, "signatureHelp", source, len(before))
            assert result and name in result["signatures"][0]["label"], (source, result)
            assert result["activeParameter"] == index, (source, result)

    for partial in ("", "l", "le"):
        before = 'list<string> a=[""];print(a[0].' + partial
        source = before + ";print(1);"
        change_source(client, uri, source)
        items = at_offset(client, uri, "completion", source, len(before))["items"]
        assert "len" in {item["label"] for item in items}, (source, items)

    # 필드 타입을 모를 때 앞의 호출이나 첨자를 떼고 다른 이름의 도움말을 보여 주면 안 된다.
    start = ('import math;struct P{int hp;};P Mk(){return P(1);}'
             'void F(){P p=Mk();list<P> lp=[p];string tag="t";print(')
    for expr in ("Mk()", "lp[0]", "(p)", "missing()", "p"):
        for field, method in (("tag", "sub"), ("math", "pow")):
            prefix = start + expr + "." + field + "."
            source = prefix + method + "(1,2));}"
            change_source(client, uri, source)
            for offset in (len(prefix), len(prefix) + 1):
                assert not at_offset(client, uri, "completion", source, offset)["items"], source
            assert at_offset(client, uri, "hover", source, len(prefix) + 1) is None, source
            assert at_offset(client, uri, "signatureHelp", source, source.index("1,2") + 2) is None, source

    tags = 'import system;set<string> tags=set<string>();print('
    for expr in ("tags[0].", "tags.clone()[0]."):
        prefix = tags + expr
        for tail in ("", "su", "sub(1,2));"):
            source = prefix + tail
            change_source(client, uri, source)
            cursor = len(prefix) + (2 if tail == "su" else 0)
            assert not at_offset(client, uri, "completion", source, cursor)["items"], source
            if tail.startswith("sub("):
                assert at_offset(client, uri, "hover", source, len(prefix) + 1) is None, source
                assert at_offset(client, uri, "signatureHelp", source, source.index("1,2") + 2) is None, source

    for prefix, call, expected, present in (
        (tags + "tags.values()[0].", 'find("x")', "string.find(string text, int start = 0)", "trim"),
        ('string s="";print((s="abc").', 'find("b")', "string.find(string text, int start = 0)", "trim"),
        ('struct P{string s;};P p=P("");print((p.s="abc").', 'find("b")', "string.find(string text, int start = 0)", "trim"),
        ('list<string> a=[""];print((a[0]="abc").', 'find("b")', "string.find(string text, int start = 0)", "trim"),
        ('map<int,string> m={};print((m[0]="abc").', 'find("b")', "string.find(string text, int start = 0)", "trim"),
        ("list<int> a=[];print((a=[1]).", "contains(1)", "list.contains(int value)", "append"),
        ('map<string,int> m={};print((m={"k":1}).', 'contains("k")', "map.contains(string key)", "keys"),
        ('string s="x";print((s.."1").', 'find("1")', "string.find(string text, int start = 0)", "trim"),
        ('string s="x";print((true?s:"y").', 'find("1")', "string.find(string text, int start = 0)", "trim"),
        ('string s="abc";print((true?s:null).', 'find("b")', "string.find(string text, int start = 0)", "sub"),
        ('string s="abc";print((false?null:s).', 'find("b")', "string.find(string text, int start = 0)", "sub"),
        ("list<int> a=[1];print((true?a:null).", "contains(1)", "list.contains(int value)", "append"),
        ('map<string,int> m={"k":1};print((false?null:m).', 'contains("k")', "map.contains(string key)", "keys"),
        ("list<int> a=[1];print(a.concat(a).", "len()", "list.len()", "append"),
        ("list<int> a=[1];print((a).", "len()", "list.len()", "append"),
        ("list<list<int>> rows=[[1]];print(rows[0].", "contains(1)", "list.contains(int value)", "append"),
        ('map<string,list<int>> m={"k":[1]};print(m["k"].', "len()", "list.len()", "append"),
        ("struct Box{list<int> data;};Box b=Box([1]);print(b.data.", "len()", "list.len()", "append"),
        ('struct P{string tag;};P Mk(){return P("x");}list<int> tag=[];print(Mk().tag.',
         'find("x")', "string.find(string text, int start = 0)", "trim"),
        ("list<int> Make(){return [1];}print(Make().", "len()", "list.len()", "append"),
        ('print((fn()->string{return "abc";})().', 'find("b")', "string.find(string text, int start = 0)", "trim"),
        ('string Name(){return "abc";}print((true?Name:null)().', 'find("b")', "string.find(string text, int start = 0)", "trim"),
        ('string Name(){return "abc";}print((true?Name:Name)().', 'find("b")', "string.find(string text, int start = 0)", "trim"),
        ('print((fn()->list<int>{return [1];})().', "contains(1)", "list.contains(int value)", "append"),
        ('print((fn()->map<string,int>{return {"k":1};})().', 'contains("k")', "map.contains(string key)", "keys"),
        ("import system;set<int> a=set<int>();print(a.union(a).", "contains(1)", "set.contains(int value)", "add"),
        ("import math;print(math.fixed(2.0,2).", 'find("1")', "string.find(string text, int start = 0)", "trim"),
        ("import system;print(system.utc_parts(0).", "len()", "map.len()", "keys"),
        ("import system;list<int> xs=[1];print(system.set(xs).", "contains(1)", "set.contains(int value)", "union"),
    ):
        for tail in ("", call.split("(")[0] + "(", call + ");"):
            source = prefix + tail
            change_source(client, uri, source)
            labels = {i["label"] for i in at_offset(client, uri, "completion", source, len(prefix))["items"]}
            assert present in labels and "int" not in labels, (source, labels)
            if tail:
                hover = at_offset(client, uri, "hover", source, len(prefix) + 1)
                signature = at_offset(client, uri, "signatureHelp", source, len(prefix) + call.index("(") + 1)
                assert expected in hover["contents"]["value"], (source, hover)
                assert expected in signature["signatures"][0]["label"], (source, signature)


def check_indirect_signatures(client, root):
    library = root / "labels.nc"
    library.write_text('public string Text(){return "abc";} public list<int> IDs(){return [1];} '
                       'string Private(){return "abc";}', encoding="utf-8")
    uri = (root / "signatures.nc").as_uri()
    open_source(client, uri, "")
    for before, tail, expected in (
        ("fn(int)->int f=fn(int x)->int{return x;};print(f(", "1));", "int f(int)"),
        ("void F(fn(string,int)->int f){print(f(", '"a",1));}', "int f(string, int)"),
        ("import labels as p;print(p.Text().find(", '"a"));', "int string.find(string text, int start = 0)"),
        ("import labels as p;print(p.IDs().contains(", "1));", "bool list.contains(int value)"),
        ("import labels as p;print((true?p.IDs:null)().contains(", "1));", "bool list.contains(int value)"),
        ("import labels as p;print((true?p.Private:null)().find(", '"a"));', None),
        ("import labels as p;print(p.Private().find(", '"a"));', None),
        ("print(Unknown(", "1));", None),
    ):
        source = before + tail
        change_source(client, uri, source)
        result = at_offset(client, uri, "signatureHelp", source, len(before))
        actual = result["signatures"][0]["label"] if result else None
        assert actual == expected, (source, actual)
    source = 'import labels as p;print(p.Text().find("a"));'
    change_source(client, uri, source)
    hover = at_offset(client, uri, "hover", source, source.index("find"))
    assert "string.find" in hover["contents"]["value"], hover
    open_source(client, library.as_uri(), 'public list<int> Text(){return [1];}')
    prefix = "import labels as p;print(p.Text()."
    change_source(client, uri, prefix)
    items = at_offset(client, uri, "completion", prefix, len(prefix))["items"]
    labels = {item["label"] for item in items}
    assert "append" in labels and "trim" not in labels, labels


def check_control_headers(client, uri):
    open_source(client, uri, "")
    start = 'string Name(){return "a";}\nvoid F(list<string> ls, map<string,int> m){\n'
    for header in ("if (", "if(false){} else if (", "while (", "switch (", "for(int i in ",
                   "for(int i in 0, ", "for(int i in 0, 2, ", "foreach(string e in "):
        for expr, expected in (("ls[0].", "trim"), ("Name().tr", "trim"), ("m.keys().", "append")):
            before = start + header + expr
            for tail in ("", "\n}", ")\n}"):
                source = before + tail
                change_source(client, uri, source)
                items = at_offset(client, uri, "completion", source, len(before))["items"]
                assert expected in {item["label"] for item in items}, (source, items)
        before = start + header + "ls[0].sub(1, "
        for tail in ("\n}", ")\n}", "))\n}"):
            source = before + tail
            change_source(client, uri, source)
            result = at_offset(client, uri, "signatureHelp", source, len(before))
            assert result and "string.sub(" in result["signatures"][0]["label"], (source, result)
            assert result["activeParameter"] == 1, (source, result)


def check_partial_conditionals(client, uri):
    start = ('struct Pt{int hp; string s;}; Pt Mk(){return Pt(1,"");} '
             'void F(bool b, Pt p, list<Pt> ls, string t){int n=b ? ')
    open_source(client, uri, start)
    for expr, label in (("ls[0].", "hp"), ("Mk().", "hp"), ("(p).", "hp"),
                        ("p.s.", "trim"), ("t.upper().", "trim")):
        for tail in ("", " : ", " : 0;}", "; int next=0;}"):
            prefix = start + expr
            source = prefix + tail
            change_source(client, uri, source)
            items = at_offset(client, uri, "completion", source, len(prefix))["items"]
            assert label in {item["label"] for item in items}, (source, items)
    for args, index in (("", 0), ('"x", ', 1)):
        prefix = start + "t.upper().find(" + args
        for tail in ("", ")", ") : 0;}"):
            source = prefix + tail
            change_source(client, uri, source)
            info = at_offset(client, uri, "signatureHelp", source, len(prefix))
            assert info and info["activeParameter"] == index and "string.find(" in info["signatures"][0]["label"], (source, info)


def check_partial_bodies(client, uri):
    sources = (
        'fn(list<int>)->int f=fn(list<int> v)->int { return v.',
        'string v="outer"; fn(list<int>)->int f=fn(list<int> v)->int { return v.',
        'fn(list<int>)->int f; f=fn(list<int> v)->int {return v.',
        'string v="outer"; fn(list<int>)->int Make(){return fn(list<int> v)->int {return v.',
        'void Run(fn(list<int>)->int f){} Run(fn(list<int> v)->int {return v.',
        'list<list<int>> xs=[[1],[2]];xs.sort(fn(list<int> v,list<int> w)->bool {return v.',
        'list<fn(list<int>)->int> callbacks=[];callbacks.append(fn(list<int> v)->int {return v.',
        'void F(int n){switch(n){case 1: list<int> v=[1]; v.',
        'void F(int n){switch(n){case 1: list<int> v=[1]; v.}}',
        'void F(list<list<int>> mat){foreach(list<int> v in mat)v.',
    )
    open_source(client, uri, sources[0])
    for source in sources:
        change_source(client, uri, source)
        items = after(client, uri, "completion", source, "v.")["items"]
        labels = {item["label"] for item in items}
        assert "append" in labels and "concat" in labels and "sub" not in labels, (source, labels)
        hover = at(client, uri, "hover", source, "v.", "v")
        assert hover and "list<int> v" in hover["contents"]["value"], (source, hover)
    source = "enum Kind{A,B}; Kind k=Kind.A; print(k.A);"
    change_source(client, uri, source)
    assert not after(client, uri, "completion", source, "k.")["items"]
    items = after(client, uri, "completion", source, "Kind.")["items"]
    assert {item["label"] for item in items} == {"A", "B"}, items
    source = "import system; set<int> a=set<int>(); a."
    change_source(client, uri, source)
    labels = {item["label"] for item in after(client, uri, "completion", source, "a.")["items"]}
    assert {"intersection", "union", "difference"} <= labels, labels


def check_completion_tokens(client, uri):
    source = """enum Color{Red,Green};
// Color.
string one = 'Color.Red';
string two = "escaped \\" Color.Red";
/* across
 Color. */ Color c=Color.Red;
string s="😀"; Color d=Color.Green;
"""
    open_source(client, uri, source)
    for marker in ("// Color.", "'Color.", '\\" Color.', "\n Color."):
        result = after(client, uri, "completion", source, marker)
        assert not result["items"], (marker, result)
    for marker in ("c=Color.", "d=Color."):
        items = after(client, uri, "completion", source, marker)["items"]
        assert {item["label"] for item in items} == {"Red", "Green"}, items
    for suffix in ('string unfinished="math.', '/* math.', '// math.'):
        text = source + suffix
        change_source(client, uri, text)
        assert not after(client, uri, "completion", text, suffix)["items"], suffix


def check_invalid_positions(client, uri):
    source = "print(1);\nprint(2);"
    open_source(client, uri, source)
    for line, character in ((999, 0), (-1, 0), (2**31-1, 0), (1e30, 0), ("0", 0), (0, -1), (0, "0")):
        params = {"textDocument": {"uri": uri}, "position": {"line": line, "character": character}}
        for method in ("hover", "signatureHelp", "completion"):
            result = request(client, "textDocument/" + method, params)
            assert (not result["items"] if method == "completion" else result is None), (params, method, result)
    hover = at(client, uri, "hover", source, "print(1)", "print")
    assert "print(scalar value, scalar suffix (optional))" in hover["contents"]["value"], hover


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


def check_editor_api(client, root):
    library = root / "annotations.nc"
    library.write_text("public enum Ink{Black,White};public struct Label{string text;};"
                       "public list<int> IDs(int limit = 10){return [limit];}int Private(){return 0;}", encoding="utf-8")
    uri = (root / "details.nc").as_uri()
    open_source(client, uri, "")

    def query(source, method="completion"):
        change_source(client, uri, source)
        result = at_offset(client, uri, method, source, len(source))
        return {i["label"]: i["detail"] for i in result["items"]} if method == "completion" else result

    assert "string value" in query("map<string,int> m; m.keys().")["append"]
    for source, index, label in (
        ("array<float>(", 0, "int size = 0"),
        ("array32<int> a = array32<int>(64, ", 1, "int fill = 0"),
        ("import system; set<string>(", 0, "list<string> values (optional)"),
        ("void Use(array<float> a){} Use(array<float>(3, ", 1, "float fill = 0.0"),
    ):
        info = query(source, "signatureHelp")
        assert info and info["activeParameter"] == index, (source, info)
        assert info["signatures"][0]["parameters"][index]["label"] == label, (source, info)
    for close in ("", ")"):
        source = "void F(map<string,int> m){\n m.keys().append(" + close + "\n int x = 0;\n}"
        change_source(client, uri, source)
        info = after(client, uri, "signatureHelp", source, "append(")
        assert info and info["signatures"][0]["parameters"][0]["label"] == "string value", info
    source = 'void F(map<string,int> m){m.keys().append("id",)\n int x = 0;}'
    change_source(client, uri, source)
    info = after(client, uri, "signatureHelp", source, 'append("id",')
    assert info and info["activeParameter"] == 1 and "int index" in info["signatures"][0]["label"], info
    assert query("list<list<int>> groups; groups[0].")["pop"] == "int list.pop()"
    assert "array32<int> source" in query("array32<int> a; a.clone().")["copy_from"]
    help_info = query('map<string,int> m; m.try_get("id", ', "signatureHelp")
    assert help_info["activeParameter"] == 1 and help_info["signatures"][0]["parameters"][1]["label"] == "out int value"
    prefix = "import annotations as p; "
    assert set(query(prefix + "p.")) == {"Ink", "Label", "IDs"}
    assert query(prefix + "p.IDs(", "signatureHelp")["signatures"][0]["label"] == "list<int> p.IDs(int limit = 10)"
    assert query(prefix + "p.IDs().")["pop"] == "int list.pop()"
    assert set(query(prefix + "p.Ink.")) == {"Black", "White"}
    assert query(prefix + "p.Label x;x.") == {"text": "string text"}
    assert "trim" in query(prefix + "p.Label x;x.text.")
    source = prefix + "p.IDs()."
    assert "pop" in query(source)
    open_source(client, library.as_uri(), 'public string IDs(){return "";}')
    def labels():
        return {i["label"] for i in at_offset(client, uri, "completion", source, len(source))["items"]}
    assert "trim" in labels() and "pop" not in labels()
    change_source(client, library.as_uri(), "public list<string> IDs(){return [];}")
    assert "pop" in labels()
    client.raw({"jsonrpc": "2.0", "method": "textDocument/didClose", "params": {"textDocument": {"uri": library.as_uri()}}})
    assert query(source)["pop"] == "int list.pop()"
    assert not query("import annotations as q; p.")
    assert not query("p.")
    (root / "renderer.nc").write_text("import annotations as a; public a.Label Make(a.Label x){return x;}", encoding="utf-8")
    prefix = "import annotations as q; import renderer as r; "
    assert query(prefix + "r.Make(", "signatureHelp")["signatures"][0]["label"] == "q.Label r.Make(q.Label x)"
    assert query(prefix + "r.Make(q.Label()).") == {"text": "string text"}


def check_module_visibility(client, root):
    (root / "choices.nc").write_text(
        "public int Pick(int a){return a*2;}public struct Row{int n;};public int quality=0;"
        "bool ready=true;int first=ready ? Pick(1) : 0;Row row=ready ? Row(1) : Row(2);"
        "if(ready)quality=1;else quality=2;", encoding="utf-8")
    uri = (root / "choose.nc").as_uri()
    source = "import choices as c; c.Row r=c.Row(c.Pick(c.quality));"
    open_source(client, uri, source)
    result = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == uri)
    assert not result["params"]["diagnostics"], result
    items = after(client, uri, "completion", source, "c.")["items"]
    assert {item["label"] for item in items} == {"Pick", "Row", "quality"}, items
    client.raw({"jsonrpc": "2.0", "method": "textDocument/didClose", "params": {"textDocument": {"uri": uri}}})


def check_indirect_types(client, root):
    leaf = root / "stats.nc"
    original = "public struct Stats{int hp;}; public int PrivateToHero(){return 7;}"
    leaf.write_text(original, encoding="utf-8")
    (root / "hero.nc").write_text(
        "import stats as s; public struct Hero{int id; s.Stats data;};"
        "public s.Stats Get(){return s.Stats(42);} public s.Stats baseStats;"
        "public int Health(s.Stats v){return v.hp;}", encoding="utf-8")
    uri = (root / "player.nc").as_uri()
    source = ("import hero; hero.Hero h; h.data.hp=3; print(hero.Get().hp); "
              "print(hero.baseStats.hp); print(hero.Health(h.data));")
    open_source(client, uri, source)
    clean = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics"
                        and m["params"]["uri"] == uri)
    assert not clean["params"]["diagnostics"], clean

    def items(marker):
        return {x["label"]: x["detail"] for x in after(client, uri, "completion", source, marker)["items"]}

    assert items("h.") == {"id": "int id", "data": "stats.Stats data"}
    assert set(items("hero.")) == {"Hero", "Get", "baseStats", "Health"}
    for marker in ("h.data.", "hero.Get().", "hero.baseStats."):
        assert items(marker) == {"hp": "int hp"}, marker
    assert "stats.Stats data" in at(client, uri, "hover", source, "h.data", "data")["contents"]["value"]
    assert after(client, uri, "signatureHelp", source, "hero.Health(")["signatures"][0]["label"] == \
        "int hero.Health(stats.Stats v)"

    # 간접 의존 파일만 바뀌어도 이전 필드와 표시 이름이 남지 않아야 한다.
    open_source(client, leaf.as_uri(), original.replace("int hp", "int health"))
    assert items("hero.Get().") == {"health": "int health"}
    change_source(client, leaf.as_uri(), original)
    assert items("hero.Get().") == {"hp": "int hp"}
    source = "import stats as base; " + source
    change_source(client, uri, source)
    assert items("h.")["data"] == "base.Stats data"
    assert after(client, uri, "signatureHelp", source, "hero.Health(")["signatures"][0]["label"] == \
        "int hero.Health(base.Stats v)"
    for path in (leaf.as_uri(), uri):
        client.raw({"jsonrpc": "2.0", "method": "textDocument/didClose", "params": {"textDocument": {"uri": path}}})


def check_error_recovery(client, root):
    local = (root / "localerror.nc").as_uri()
    head = 'void A(){\nstring s="unfinished;'
    tail = '\n}\nvoid F(string t){print(t.upper().find("x"));}'
    open_source(client, local, head + tail)
    for line in (head, "void A(){\nint n=0x;", "void A(){\n$x;", "void A(){\nfloat n=1e+;"):
        source = line + tail
        change_source(client, local, source)
        labels = {item["label"] for item in after(client, local, "completion", source, "t.upper().")["items"]}
        assert "find" in labels, line
        assert "string.find" in at(client, local, "hover", source, ".find", "find")["contents"]["value"]
        assert after(client, local, "signatureHelp", source, ".find(")["activeParameter"] == 0

    lib = (root / "damaged.nc").as_uri()
    main = (root / "usingdamage.nc").as_uri()
    source = "import damaged as d; d.Pt p; print(d.First(1)); print(p.hp); print(d.Last());"
    def module(body, name="Last"):
        return ('public struct Pt{int hp;}; public int First(int n){return n;}\n'
                'void Work(){' + body + '}\npublic string ' + name + '(){return "ok";}')
    open_source(client, lib, module("if(true { }"))
    open_source(client, main, source)
    first = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics"
                        and m["params"]["uri"] == lib and m["params"]["diagnostics"])
    assert "delimiter" in first["params"]["diagnostics"][0]["message"], first
    broken = ("if(true { }", "int x=(1;", "}", "{", 'string s="abc;', "string s='abc;")
    for body in broken:
        change_source(client, lib, module(body))
        names = {item["label"] for item in after(client, main, "completion", source, "print(d.")["items"]}
        assert names == {"Pt", "First", "Last"}, (body, names)
        assert "hp" in {item["label"] for item in after(client, main, "completion", source, "p.")["items"]}
        assert "int n" in after(client, main, "signatureHelp", source, "d.First(")["signatures"][0]["label"]
        assert "string" in at(client, main, "hover", source, "d.Last", "Last")["contents"]["value"]

    # 유효한 이전 버전이 없어도 동작하고, 오류가 남아 있는 동안 바뀐 공개 이름을 바로 반영한다.
    change_source(client, lib, module("int n=(1;", "Renamed"))
    names = {item["label"] for item in after(client, main, "completion", source, "print(d.")["items"]}
    assert "Renamed" in names and "Last" not in names, names
    change_source(client, lib, module("int n=1;"))
    assert "Last" in {item["label"] for item in after(client, main, "completion", source, "print(d.")["items"]}
    final = client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics"
                        and m["params"]["uri"] == lib and not m["params"]["diagnostics"])
    assert final["params"]["version"] == 1 + len(broken) + 2, final


def check_input_deadlines(exe, root):
    # 파일명 순서와 마감 순서가 다르다. 불완전한 입력은 다음 진단을 막아서는 안 된다.
    first, second = [(root / name).as_uri() for name in ("z_wait.nc", "a_wait.nc")]
    for eof in (False, True):
        client = Session(exe, "--lsp", root)
        try:
            def diagnostic():
                return client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics")["params"]

            request(client, "initialize", {"capabilities": {}})
            for uri in (first, second):
                open_source(client, uri, "int a=1;")
                assert diagnostic()["uri"] == uri
            # 같은 문서를 다시 편집하면 예전 예약은 사라지고 새 마감으로 맨 뒤로 이동한다.
            for uri, version in ((second, 2), (first, 2), (second, 3)):
                client.raw({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
                    "textDocument": {"uri": uri, "version": version}, "contentChanges": [{"text": "int a=missing;"}]}},
                    flush=False)
            frame = client.frame({"jsonrpc": "2.0", "id": 77, "method": "textDocument/hover", "params": {
                "textDocument": {"uri": first}, "position": {"line": 0, "character": 4}}})
            split = 8 if eof else len(frame) - 2
            client.process.stdin.write(frame[:split])
            client.process.stdin.flush()
            for uri, version in ((first, 2), (second, 3)):
                published = diagnostic()
                assert (published["uri"], published["version"]) == (uri, version), published
                assert "missing" in published["diagnostics"][0]["message"], published

            # 마지막 진단 뒤에도 진행 중이던 읽기를 재사용한다. EOF와 요청 완성 모두 종료까지 기다린다.
            if eof:
                client.process.stdin.close()
                client.process.stdin = None
            else:
                client.process.stdin.write(frame[split:])
                client.process.stdin.flush()
                hover = client.wait(lambda m: m.get("id") == 77)["result"]
                assert "int a" in hover["contents"]["value"], hover
                # 진단이 예약된 동안 다른 요청과 종료가 도착해도 추가 입력을 기다리지 않는다.
                change_source(client, first, "int a=2;")
                assert at(client, first, "hover", "int a=2;", "int a", "a")["contents"]
                request(client, "shutdown", {})
                client.raw({"jsonrpc": "2.0", "method": "exit"})
            client.exit_cleanly()
        finally:
            client.close()


def check_diagnostic_queue(client, root):
    uri = (root / "queued.nc").as_uri()
    source = 'int n=0;\nstring s="hi";print(s.len());'
    open_source(client, uri, source)

    def published(m):
        return m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == uri

    assert client.wait(published)["params"]["version"] == 1
    begin = len(client.history)
    # 같은 줄의 앞선 변경을 반영한 좌표다. 중간 버전은 오류이고 마지막 버전은 정상이다.
    for version in range(2, 22):
        edit = {"range": {"start": {"line": 0, "character": 6}, "end": {"line": 0, "character": 7}},
                "text": "x" if version < 21 else "1"}
        client.raw({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
            "textDocument": {"uri": uri, "version": version}, "contentChanges": [edit]}}, flush=False)
    items = after(client, uri, "completion", source, "print(s.")["items"]
    assert "trim" in {item["label"] for item in items}
    assert not any(published(m) for m in client.history[begin:]), client.history[begin:]
    last = client.wait(published)["params"]
    assert last["version"] == 21 and not last["diagnostics"], last

    # 닫은 문서의 예약 검사는 같은 URI를 다시 열어도 실행하지 않는다.
    change_source(client, uri, "int n=unknown;")
    client.raw({"jsonrpc": "2.0", "method": "textDocument/didClose", "params": {"textDocument": {"uri": uri}}})
    open_source(client, uri, source)
    current = client.wait(published)["params"]
    assert current.get("version") == 1 and not current["diagnostics"], current


def check_watched_imports(client, root):
    folder = root / "watched scripts"
    folder.mkdir()
    # 상위 폴더의 열린 문서와 Lib 파일은 누락된 로컬 모듈을 대신할 수 없다.
    open_source(client, (root / "api.nc").as_uri(), 'public string Get(int id){return "parent";}')
    (folder / "Lib").mkdir()
    (folder / "Lib" / "api.nc").write_text('public string Get(int id){return "lib";}', encoding="utf8")
    library = folder / "api.nc"
    uri = (folder / "entry.nc").as_uri()
    source = 'import api; string s=api.Get(1); print(api.Get(1).len());'
    original = 'public string Get(int id){return "ok";}'
    changed = 'public list<int> Get(int id, int count){return [id];}'

    # 자동완성 응답을 기다리는 동안 먼저 도착한 진단도 이번 변경의 결과다.
    since = len(client.history)

    def notify(kind, file=library):
        nonlocal since
        since = len(client.history)
        client.raw({"jsonrpc": "2.0", "method": "workspace/didChangeWatchedFiles",
                    "params": {"changes": [{"uri": file.as_uri(), "type": kind}]}})

    def published(message):
        return message.get("method") == "textDocument/publishDiagnostics" and message["params"]["uri"] == uri

    def diagnostics():
        received = next((m for m in reversed(client.history[since:]) if published(m)), None)
        msg = (received or client.wait(published))["params"]
        assert msg["version"] == 1, msg
        return [d["message"] for d in msg["diagnostics"]]

    def members():
        items = after(client, uri, "completion", source, "print(api.Get(1).")["items"]
        return {item["label"] for item in items}

    open_source(client, uri, source)
    assert any("module not found" in e for e in diagnostics())
    library.write_text(original, encoding="utf8")
    notify(1)
    # 서버가 진단을 먼저 보낸 순서도 시간 지연에 의존하지 않고 검사한다.
    client.wait(published)
    assert "trim" in members()
    assert not diagnostics()
    library.write_text(changed, encoding="utf8")
    notify(2)
    info = after(client, uri, "signatureHelp", source, "api.Get(")
    assert info and "int count" in info["signatures"][0]["label"], info
    hover = at(client, uri, "hover", source, "api.Get(1)", "Get")
    assert hover and "list<int>" in hover["contents"]["value"], hover
    assert "append" in members() and "trim" not in members()
    assert diagnostics()
    library.unlink()
    notify(3)
    assert not members()
    assert any("module not found" in e for e in diagnostics())

    # 저장되지 않은 편집본이 디스크 변경보다 우선한다. 닫으면 다시 디스크를 본다.
    open_source(client, library.as_uri(), original)
    assert "trim" in members()
    library.write_text(changed, encoding="utf8")
    notify(1)
    assert "trim" in members()
    assert not diagnostics()
    since = len(client.history)
    client.raw({"jsonrpc": "2.0", "method": "textDocument/didClose",
                "params": {"textDocument": {"uri": library.as_uri()}}})
    assert "append" in members()
    assert diagnostics()

    # 예약 중에 자동완성이 준비한 모듈도 추가 변경이 오면 폐기해야 한다.
    library.write_text(original, encoding="utf8")
    notify(2)
    assert "trim" in members()
    library.write_text(changed, encoding="utf8")
    notify(2)
    assert "append" in members()
    assert diagnostics()

    # 저장 작업이 삭제와 생성으로 나뉘어도 마지막 내용 한 번만 검사한다.
    other = (folder / "other.nc").as_uri()
    open_source(client, other, "int ok=1;")
    client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == other)
    since = len(client.history)
    library.write_text(original, encoding="utf8")
    client.raw({"jsonrpc": "2.0", "method": "workspace/didChangeWatchedFiles", "params": {
        "changes": [{"uri": library.as_uri(), "type": kind} for kind in (3, 1, 2)]}})
    assert not diagnostics()
    assert "trim" in members()
    targets = [m["params"]["uri"] for m in client.history[since:] if m.get("method") == "textDocument/publishDiagnostics"]
    assert targets == [uri], targets

    # 직접 가져오지 않은 파일이 바뀌어도 해당 경로를 거친 루트만 다시 검사한다.
    leaf = folder / "leaf.nc"
    leaf.write_text('public string Text(){return "ok";}', encoding="utf8")
    library.write_text('import leaf; public string Get(int id){return leaf.Text();}', encoding="utf8")
    notify(2)
    assert not diagnostics()
    leaf.write_text('public string Text(){return undeclared;}', encoding="utf8")
    notify(2, leaf)
    def leaf_errors():
        return client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                           m["params"]["uri"].lower() == leaf.as_uri().lower())["params"]["diagnostics"]
    assert any("undeclared" in d["message"] for d in leaf_errors())
    leaf.write_text('public string Text(){return "fixed";}', encoding="utf8")
    notify(2, leaf)
    assert not leaf_errors()


def check_incremental(client, root):
    uri = (root / "incremental.nc").as_uri()
    source = 'string s="😀"; import math; math.'
    open_source(client, uri, source)
    def pos(text):
        return {"line": 0, "character": len(text.encode("utf-16-le")) // 2}
    def change(version, edits):
        client.raw({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
            "textDocument": {"uri": uri, "version": version},
            "contentChanges": [{"range": {"start": pos(a), "end": pos(b)}, "text": t} for a, b, t in edits]}})
    def labels():
        return {i["label"] for i in at_offset(client, uri, "completion", source, len(source))["items"]}
    assert "sin" in labels()
    for version, char in enumerate("si", 2):
        change(version, [(source, source, char)])
        source += char
        assert "sin" in labels() and all(name.startswith(source.split(".")[-1]) for name in labels())
    client.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics"
                and m["params"]["uri"] == uri and m["params"].get("version") == 3)
    change(2, [("", source, "unknown.")])
    assert "sin" in labels()
    stale = request(client, "textDocument/completion", {"textDocument": {"uri": uri, "version": 1}, "position": pos(source)})
    assert stale["items"] == []
    change(4, [("", source, "list<int> a;a."), ("list<int> a;a.", "list<int> a;a.", "ap")])
    source = "list<int> a;a.ap"
    assert labels() == {"append"}
    change(5, [("", "list<int>", "string"), ("string a;a.", "string a;a.ap", "")])
    source = "string a;a."
    assert "trim" in labels() and "append" not in labels()
    client.raw({"jsonrpc": "2.0", "method": "textDocument/didClose", "params": {"textDocument": {"uri": uri}}})
    open_source(client, uri, "list<int> a;a.")
    source = "list<int> a;a."
    assert "append" in labels() and "trim" not in labels()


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
        check_navigation(exe, root)
        check_preserved_paths(exe, root)
        check_library_path(exe, root)
        check_input_deadlines(exe, root)
        client = Session(exe, "--lsp", root)
        try:
            request(client, "initialize", {"capabilities": {}})
            check_flat_symbols(client, root)
            check_error_recovery(client, root)
            check_diagnostic_queue(client, root)
            check_watched_imports(client, root)
            check_editor_api(client, root)
            check_module_visibility(client, root)
            check_indirect_types(client, root)
            check_incremental(client, root)
            check_scopes(client, (root / "scopes.nc").as_uri())
            check_unfinished_scope(client, (root / "scopes.nc").as_uri())
            check_incomplete_return(client, (root / "return.nc").as_uri())
            check_unicode_escapes(client, (root / "escapes.nc").as_uri())
            check_module_encoding(client, root)
            check_discarded_branches(client, (root / "branches.nc").as_uri())
            check_unknown_types(client, (root / "unknown.nc").as_uri())
            check_hover_tokens(client, (root / "tokens.nc").as_uri())
            check_signature_context(client, (root / "calls.nc").as_uri())
            check_indirect_signatures(client, root)
            check_reserved_names(client, (root / "reserved.nc").as_uri())
            check_scalar_conversions(client, (root / "conversions.nc").as_uri())
            check_enum_hints(client, root)
            check_partial_enums(client, root)
            check_method_scopes(client, (root / "methods.nc").as_uri())
            check_control_headers(client, (root / "control-headers.nc").as_uri())
            check_partial_conditionals(client, (root / "partial-conditionals.nc").as_uri())
            check_partial_bodies(client, (root / "partial-bodies.nc").as_uri())
            check_member_tokens(client, (root / "member-tokens.nc").as_uri())
            check_chained_receivers(client, (root / "chains.nc").as_uri())
            check_completion_tokens(client, (root / "completion.nc").as_uri())
            check_invalid_positions(client, (root / "positions.nc").as_uri())
            check_shared_module_read(client, root)
            request(client, "shutdown", {})
            client.raw({"jsonrpc": "2.0", "method": "exit"})
            client.exit_cleanly()
        finally:
            client.close()


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
