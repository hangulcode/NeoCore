import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def check_library_path(console, directory):
    # 실행 폴더, 진입점 옆, 지정한 폴더에 같은 이름을 두어 경로 선택과 재검색 금지를 검증한다.
    app = directory / "App"
    lib = directory / "Shared Lib"
    app.mkdir()
    lib.mkdir()
    for base, value in ((directory, 10), (app, 20), (lib, 30)):
        (base / "value.nc").write_text("public int Get(){return " + str(value) + ";}", encoding="utf-8")
        (base / "relay.nc").write_text("import value; public int Read(){return value.Get();}", encoding="utf-8")
    entry = app / "entry.nc"
    entry.write_text("import relay; import value; print(relay.Read()+value.Get());", encoding="utf-8")

    def run(*args):
        return subprocess.run([str(console), *args], cwd=directory, capture_output=True,
                              text=True, encoding="utf-8", errors="replace", timeout=15)

    checks = 0
    for flags, expected in (([], "40"), (["--lib-path", lib.name], "60"),
                            (["--preserve-path-case", "--lib-path", str(lib)], "60")):
        result = run(*flags, "--file", str(entry))
        assert result.returncode == 0 and result.stdout.strip() == expected, result
        checks += 1

    # 반복 import는 한 번만 초기화하고, 중첩 의존성이 없으면 진입점 옆의 파일도 쓰지 않는다.
    (lib / "value.nc").write_text('print("init"); public int Get(){return 30;}', encoding="utf-8")
    result = run("--file", str(entry), "--lib-path", str(lib))
    assert result.returncode == 0 and result.stdout.splitlines() == ["init", "60"], result
    checks += 1
    (lib / "value.nc").unlink()
    for mode in ("--file", "--check", "--emit-backend"):
        result = run(mode, str(entry), "--lib-path", lib.name)
        assert result.returncode == 1 and "module not found: value" in result.stderr, result
        assert "shared lib/value.nc" in result.stderr.replace("\\", "/").lower(), result
        checks += 1

    # 작업 모듈과 그 안에서 가져온 파일에도 같은 고정 폴더를 적용한다.
    worker = app / "job.nc"
    worker.write_text('import jobs; JobPool pool=jobs.open("jobworker",1); pool.close(); print("ready");', encoding="utf-8")
    (app / "jobworker.nc").write_text("int wrong=unknown;", encoding="utf-8")
    result = run("--file", str(worker), "--lib-path", str(lib))
    assert result.returncode == 1 and "module not found: jobworker" in result.stderr, result
    (lib / "jobworker.nc").write_text("import relay; export void Start(array<float> data){print(relay.Read());}", encoding="utf-8")
    (lib / "value.nc").write_text("public int Get(){return 30;}", encoding="utf-8")
    result = run("--file", str(worker), "--lib-path", lib.name)
    assert result.returncode == 0 and result.stdout.strip() == "ready", result
    checks += 2

    for args in (["--lib-path"], ["--lib-path", ""], ["--lib-path", "--file", str(entry)],
                 ["--lib-path", lib.name, "--lib-path", app.name, "--file", str(entry)],
                 ["--dap", "--lib-path", lib.name]):
        result = run(*args)
        assert result.returncode == 2 and "--lib-path" in result.stderr, result
        checks += 1
    return checks


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--console", required=True)
    options = parser.parse_args()
    console = Path(options.console).resolve()
    checks = 0
    with tempfile.TemporaryDirectory(prefix="neocore-module-") as temporary:
        directory = Path(temporary) / "unicode-\uac80\uc99d"
        directory.mkdir()
        (directory / "nested").mkdir()
        checks += check_library_path(console, directory)

        def write(name, source):
            path = directory / name
            path.write_text(source, encoding="utf-8-sig")
            return path

        def run(path, extra=(), mode="--file"):
            return subprocess.run([str(console), "--debug", mode, str(path), *extra],
                                  capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=15)

        # 진입점과 두 단계에 걸쳐 읽은 모듈 모두 같은 경로 규칙으로 진단한다.
        (directory / "MyGame").mkdir()
        for switches in ((), ("--preserve-path-case",)):
            entry = write("MyGame/Main.nc", "print(missingName);")
            result = run(entry, switches, "--check")
            folded = os.name == "nt" and not switches
            expected = "/mygame/main.nc" if folded else "/MyGame/Main.nc"
            assert result.returncode == 1 and expected in result.stderr.replace("\\", "/"), result
            entry = write("MyGame/Main.nc", "import Tools; print(Tools.Read());")
            write("MyGame/Tools.nc", "import Values; public int Read(){return Values.Get();}")
            write("MyGame/Values.nc", "public int Get(){return missingName;}")
            result = run(entry, switches, "--check")
            expected = "/mygame/values.nc" if folded else "/MyGame/Values.nc"
            assert result.returncode == 1 and expected in result.stderr.replace("\\", "/"), result
            write("MyGame/Values.nc", "public int Get(){return 123;}")
            result = run(entry, switches)
            assert result.returncode == 0 and result.stdout.strip() == "123", result
            # 명령 앞에 옵션을 주어도 작업 모듈의 컴파일 오류까지 같은 규칙을 따른다.
            worker = write("MyGame/WorkerTest.nc", 'import jobs; JobPool pool=jobs.open("MyWorker",1);')
            write("MyGame/MyWorker.nc", "public int Run(){return missingName;}")
            result = subprocess.run([str(console), *switches, "--file", str(worker)], capture_output=True,
                                    text=True, encoding="utf-8", errors="replace", timeout=15)
            expected = "/mygame/myworker.nc" if folded else "/MyGame/MyWorker.nc"
            assert result.returncode == 1 and expected in result.stderr.replace("\\", "/"), result
            checks += 4

        # 같은 이름의 파일이 상위 폴더와 Lib 양쪽에 있어도 선택한 경로만 읽는다.
        for other in (directory, directory / "Lib", directory / "nested" / "Lib"):
            other.mkdir(exist_ok=True)
            (other / "sibling.nc").write_text("public int Read(){return 900;}", encoding="utf-8")
        entry = write("nested/entry.nc", "import sibling;print(sibling.Read());")
        for mode in ("--file", "--check", "--emit-backend"):
            result = run(entry, mode=mode)
            assert result.returncode == 1 and "module not found: sibling" in result.stderr, result
            assert "/nested/sibling.nc" in result.stderr.replace("\\", "/"), result
            checks += 1
        job = write("nested/job.nc", 'import jobs; JobPool pool=jobs.open("sibling", 1);')
        result = run(job)
        assert result.returncode == 1 and "module not found: sibling" in result.stderr, result
        checks += 1

        local = directory / "nested" / "sibling.nc"
        local.mkdir()
        result = run(entry)
        assert result.returncode == 1 and "cannot read module file" in result.stderr and "sibling.nc" in result.stderr, result
        local.rmdir()
        checks += 1
        write("nested/sibling.nc", "public int Read(){return 100;}")
        if os.name == "nt":
            import _winapi
            for share in (0, 7):
                handle = _winapi.CreateFile(str(local), _winapi.GENERIC_WRITE, share, 0, _winapi.OPEN_EXISTING, 0, 0)
                try:
                    result = run(entry)
                finally:
                    _winapi.CloseHandle(handle)
                if share:
                    assert result.returncode == 0 and result.stdout.strip() == "100", result
                else:
                    assert result.returncode == 1 and "cannot read module file" in result.stderr, result
                    assert "sibling.nc" in result.stderr and "sharing violation" in result.stderr, result
                checks += 1

        entry = write("encoding.nc", "import broken;print(broken.Read());")
        for prefix in [b"", b"\xef\xbb\xbf"]:
            for invalid, reason in [(b"\xff", "invalid UTF-8"), (b"\0", "NUL character is not allowed in source")]:
                (directory / "broken.nc").write_bytes(
                    prefix + b'// module\r\npublic string Read(){\r\n return "a' + invalid + b'b";\r\n}')
                for mode in ["--file", "--check", "--emit-backend"]:
                    result = run(entry, mode=mode)
                    diagnostic = result.stdout + result.stderr
                    assert result.returncode != 0 and "broken.nc:3:11:" in diagnostic, diagnostic
                    assert diagnostic.count("broken.nc") == 1 and reason in diagnostic, diagnostic
                    assert "UTF-16" not in diagnostic, diagnostic
                    checks += 1

        comment = write("comment.nc", "int x=1; // a\0 x=2;\nprint(x);")
        for mode in ["--file", "--check", "--emit-backend"]:
            result = run(comment, mode=mode)
            assert result.returncode != 0 and not result.stdout, result
            assert "comment.nc:1:14: NUL character is not allowed in source" in result.stderr, result
            checks += 1

        write("state.nc", "public int value=1;value+=1;")
        second_name = "STATE" if os.name == "nt" else "state"
        write("root.nc", "import state as first;first.value=7;import " + second_name + " as second;"
              "if(second.value!=7){int zero=0;print(1/zero);}print(\"module identity ok\");")
        result = run(directory / "nested" / ".." / "root.nc")
        assert result.returncode == 0 and "module identity ok" in result.stdout, result.stdout + result.stderr
        checks += 1

        line_file = directory / "line_endings.nc"
        for ending in (b"\r", b"\r\n", b"\n"):
            line_file.write_bytes(ending.join((b"int x=1;", b"// ignore print(99);", b"print(x+2);")))
            result = run(line_file)
            assert result.returncode == 0 and "3" in result.stdout.splitlines(), result.stdout + result.stderr
            checks += 1
        line_file.write_bytes(b"// heading\r\n\r/* block\ncomment */\rprint(unknown);")
        result = run(line_file, mode="--check")
        assert result.returncode == 1 and "line_endings.nc:5:7:" in result.stderr, result.stderr
        checks += 1

        # 공유 모듈의 구문 오류는 한 번만 세고 뒤의 독립된 import 오류까지 보고한다.
        broken_source = "int x=];"
        write("broken_shared.nc", broken_source)
        for name in ("first", "second", "third"):
            write(name + ".nc", "import broken_shared;")
        entry = write("shared_errors.nc", "import first;\nimport second;\nimport third;\nimport absent;")
        shared_error = "broken_shared.nc:1:7: unmatched delimiter in module source"
        for limit, count in (("3", 2), ("1", 1)):
            result = run(entry, ("--max-errors", limit), mode="--check")
            lines = result.stderr.splitlines()
            assert result.returncode == 1 and len(lines) == count, result.stderr
            assert lines[0].endswith(shared_error), result.stderr
            if count == 2:
                assert "shared_errors.nc:4:1: module not found: absent" in lines[1], result.stderr
            checks += 1

        # 파일이 다르면 같은 위치에서 나온 같은 메시지도 각각 남긴다.
        write("broken_other.nc", broken_source)
        entry = write("distinct_errors.nc", "import broken_shared;\nimport broken_other;")
        result = run(entry, mode="--check")
        lines = result.stderr.splitlines()
        assert result.returncode == 1 and len(lines) == 2, result.stderr
        assert lines[0].endswith(shared_error), result.stderr
        assert lines[1].endswith("broken_other.nc:1:7: unmatched delimiter in module source"), result.stderr
        checks += 1

        self_import = write("self.nc", "import self;public int Read(){return 1;}")
        result = run(directory / "nested" / ".." / self_import.name)
        assert result.returncode != 0 and "cyclic module import" in result.stderr, result.stdout + result.stderr
        assert "self.nc:1:" in result.stderr, result.stderr
        checks += 1

        entry = write("names.nc", "import declarations;")
        reasons = {"fn": "; 'fn' introduces a function type or lambda",
                   "set": "; 'set' introduces a set type or constructor",
                   "coroutine": "; 'coroutine' introduces a coroutine type"}
        variable_lines = ("public int @ = 1;", "const int @ = 1;", "void F(){ int @; }",
                          "void G(int @){}", "for (int @ in 0, 2) {}",
                          "foreach (int @ in [1]) {}", "fn(int)->int f = fn(int @)->int { return 0; };")
        for name in ("fn", "any", "set"):
            for line in variable_lines:
                column = line.index("@") + 1
                write("declarations.nc", "\n" + line.replace("@", name))
                result = run(entry, mode="--check")
                expected = f"declarations.nc:2:{column}: '{name}' is reserved and cannot be used as a variable name"
                assert result.returncode == 1 and expected + reasons.get(name, "") in result.stderr, result.stderr
                checks += 1

        for name, role, line in (("fn", "function", "public int @(){return 7;}"),
                                 ("set", "function", "public int @(){return 7;}"),
                                 ("fn", "struct", "public struct @ {int value;};"),
                                 ("set", "struct", "public struct @ {int value;};"),
                                 ("coroutine", "struct", "public struct @ {int value;};")):
            declarations = write("declarations.nc", "\n" + line.replace("@", name))
            column = line.index("@") + 1
            expected = (f"declarations.nc:2:{column}: '{name}' is reserved and cannot be used as a {role} name"
                        + reasons[name])
            for path in (declarations, entry):
                result = run(path, mode="--check")
                assert result.returncode == 1 and expected in result.stderr, result.stderr
                checks += 1

        reserved = ("is", "as", "out")
        lines = variable_lines + ("public struct @ {int value;};", "enum @ {A};", "int @(){return 1;}",
                                  "struct Box{int @;};", "enum Mode{ @ };")
        for name in reserved:
            # 한 파일에 모아 오류 복구와 모든 선언 위치를 두 컴파일 경로에서 확인한다.
            write("declarations.nc", "\n".join(lines).replace("@", name))
            for mode in ("--check", "--emit-backend"):
                for path in (declarations, entry):
                    result = run(path, ("--max-errors", "30"), mode=mode)
                    assert result.returncode == 1 and len(result.stderr.splitlines()) == len(lines), result.stderr
                    for number, line in enumerate(lines, 1):
                        expected = f"declarations.nc:{number}:{line.index('@') + 1}: '{name}' is reserved"
                        assert expected in result.stderr, result.stderr
                        checks += 1
            # 같은 이름의 전역 변수가 있으면 모듈에서 반복 변수 대신 전역 변수에 쓰던 경우다.
            for line in ("int @=9;for(int @ in 0,3){@+=1;}print(@);", "int v=@;"):
                write("declarations.nc", line.replace("@", name))
                for path in (declarations, entry):
                    result = run(path)
                    expected = f"declarations.nc:1:{line.index('@') + 1}: '{name}' is reserved"
                    assert result.returncode == 1 and expected in result.stderr and not result.stdout, result
                    checks += 1
            result = run(write("bad_module.nc", "import " + name + ";"), mode="--check")
            assert result.returncode == 1 and f"bad_module.nc:1:8: '{name}' is reserved" in result.stderr, result.stderr
            checks += 1

        write("helper.nc", "public int Read(){return 1;}")
        for name in ("fn", "set") + reserved:
            result = run(write("alias.nc", "\nimport helper as " + name + ";"), mode="--check")
            assert result.returncode == 1 and "alias.nc:2:18:" in result.stderr and "reserved" in result.stderr, result.stderr
            checks += 1

        declarations = write("declarations.nc", "\nstruct fn {int value;};\nint set=1;print(set);")
        result = run(declarations, ("--max-errors", "10"), mode="--check")
        assert result.returncode == 1 and result.stderr.count("declarations.nc:2:8:") == 1, result.stderr
        assert "declarations.nc:3:5: 'set' is reserved" in result.stderr, result.stderr
        checks += 1

        write("declarations.nc", "public struct Box{int fn;int set;};")
        fields = write("fields.nc", "import declarations as d;d.Box x=d.Box(1,2);"
                       "x.fn+=3;x.set=x.fn+x.set;print(x.fn*10+x.set);")
        result = run(fields)
        assert result.returncode == 0 and result.stdout.splitlines() == ["46"], result.stdout + result.stderr
        checks += 1

        for source, expected in (("int coroutine=2;int alias=3;int output=4;print(coroutine+alias+output);", "9"),
                                 ("int coroutine(){return 13;} print(coroutine());", "13")):
            result = run(write("contextual.nc", source))
            assert result.returncode == 0 and result.stdout.splitlines() == [expected], result.stdout + result.stderr
            checks += 1

        write("wrong.nc", "// module diagnostic\npublic int Read(){return \"wrong\";}")
        diagnostic_root = write("diagnostic.nc", "import wrong;print(wrong.Read());")
        result = run(diagnostic_root)
        assert result.returncode != 0 and "wrong.nc:2:" in result.stderr, result.stdout + result.stderr
        checks += 1

        write("secret.nc", 'int state=1;state+=1;const int LIMIT=5;struct Hidden{int value;};'
              'int Add(int x){return state+LIMIT+x;}public int Read(){return state;}print("PRIVATE_INIT");')
        forms = (("Add", "print(s.Add(3));"), ("state", "print(s.state);"),
                 ("LIMIT", "print(s.LIMIT);"), ("Hidden", "s.Hidden h=s.Hidden(4);print(h.value);"))
        for symbol, body in forms:
            entry = write("private_entry.nc", "import secret as s;\n" + body)
            for mode in ("--file", "--check"):
                result = run(entry, mode=mode)
                assert result.returncode == 1 and "module member is not public: " + symbol in result.stderr, result.stdout + result.stderr
                assert "private_entry.nc:2:" in result.stderr, result.stderr
                checks += 1
                result = run(entry, ("--entry-private-access",), mode)
                assert result.returncode == 0, result.stdout + result.stderr
                if mode == "--check":
                    assert "PRIVATE_INIT" not in result.stdout, result.stdout
                checks += 1

        write("reader.nc", "import secret;public int Read(){return secret.Read();}")
        entry = write("private_entry.nc", 'import secret as first;import reader;first.state=7;'
                      'import secret as second;first.Hidden h=first.Hidden(first.LIMIT);'
                      'if(second.state!=7||reader.Read()!=7||first.Add(3)!=15||h.value!=5){int z=0;print(1/z);}'
                      'print("PRIVATE_OK");')
        result = run(directory / "nested" / ".." / entry.name, ("--entry-private-access",))
        assert result.returncode == 0 and "PRIVATE_OK" in result.stdout, result.stdout + result.stderr
        assert result.stdout.count("PRIVATE_INIT") == 1, result.stdout
        checks += 1
        result = run(entry)
        assert result.returncode == 1 and "not public" in result.stderr, result.stdout + result.stderr
        checks += 1

        write("private_error.nc", "int Fail(){\nint zero=0;return 1/zero;\n}")
        entry = write("private_entry.nc", "import private_error as p;print(p.Fail());")
        result = run(entry, ("--entry-private-access",))
        assert result.returncode == 1 and "private_error.nc:2:" in result.stderr, result.stdout + result.stderr
        assert "division by zero" in result.stderr, result.stderr
        checks += 1

        for symbol, body in forms:
            write("intruder.nc", "import secret as s;\nvoid Probe(){" + body + "}")
            entry = write("private_entry.nc", "import intruder;print(1);")
            for mode in ("--file", "--check"):
                result = run(entry, ("--entry-private-access",), mode)
                assert result.returncode == 1 and "module member is not public: " + symbol in result.stderr, result.stdout + result.stderr
                assert "intruder.nc:2:" in result.stderr, result.stderr
                checks += 1

        for body, message in (("s.LIMIT=9;", "cannot modify a const"),
                              ('int n=s.Add("wrong");', "cannot convert"),
                              ("int n=s.missing;", "module has no member")):
            entry = write("private_entry.nc", "import secret as s;" + body)
            result = run(entry, ("--entry-private-access",), "--check")
            assert result.returncode == 1 and message in result.stderr, result.stdout + result.stderr
            checks += 1

        for arguments in ([], ["--run", "hello"], ["--smoke"], ["--dap"], ["--lsp"], ["--emit-backend", str(entry)]):
            result = subprocess.run([str(console), "--entry-private-access", *arguments],
                                    capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=15)
            assert result.returncode == 2 and "--entry-private-access requires --file" in result.stderr, result.stdout + result.stderr
            checks += 1

    print("NeoCore module CLI regression: " + str(checks) + " checks passed")


if __name__ == "__main__":
    main()
