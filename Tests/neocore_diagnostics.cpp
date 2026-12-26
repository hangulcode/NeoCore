#include "NeoCore.h"
#include "NeoCoreCompiler.h"
#include "NeoCoreHostSchema.h"
#include <cstdio>
#include <set>
#include <vector>

namespace
{
int checks=0,failures=0;
void Check(bool condition,const std::string& label)
{++checks;if(!condition){++failures;std::fprintf(stderr,"FAIL: %s\n",label.c_str());}}

void CompareDiagnostics(const std::string& label, const std::string& source, std::size_t expected,
    std::size_t limit=100, const NeoCore::HostSchema* schema=nullptr,
    const std::vector<int>& lines={})
{
    using namespace NeoCore;
    StaticCompileResult editor, runtime;
    const bool full = CompileStaticSource(source,editor,schema,nullptr,limit);
    const bool streamed = CompileStaticSource(source,runtime,schema,nullptr,limit,nullptr,{},
        nullptr,nullptr,nullptr,true);
    bool same = !full && !streamed && editor.diagnostics.size()==expected &&
        runtime.diagnostics.size()==expected && runtime.diagnosticsTruncated==editor.diagnosticsTruncated;
    for(std::size_t i=0;same && i<expected;++i)
    {
        const auto& a=editor.diagnostics[i];
        const auto& b=runtime.diagnostics[i];
        same = a.line==b.line && a.column==b.column && a.message==b.message &&
            (lines.empty() || (lines.size()==expected && b.line==lines[i]));
    }
    Check(same && runtime.errorMessage==editor.errorMessage && runtime.errorLine==editor.errorLine &&
        runtime.errorColumn==editor.errorColumn && runtime.loweredSource.empty() &&
        runtime.typedIR.nodes.empty() && !runtime.typedIR.stream,
        label+" (editor "+std::to_string(editor.diagnostics.size())+", compiler "+
        std::to_string(runtime.diagnostics.size())+")");
}

void SourceEncoding()
{
    using namespace NeoCore;
    const std::string bom = "\xEF\xBB\xBF";
    const std::string bad(1, char(0xFF));
    const std::string file = "encoding.nc";
    const auto checkError = [&](const std::string& source, int line, int column, const std::string& label, const char* reason) {
        StaticCompileResult checked;
        Check(!CompileStaticSource(source, checked) && checked.diagnostics.size() == 1 &&
            checked.errorLine == line && checked.errorColumn == column &&
            checked.errorMessage.find(reason) != std::string::npos, "encoding location: " + label);
        CompareDiagnostics("encoding in both frontend modes: " + label, source, 1);
        Error error;
        Check(!Program::Compile(source, error, file) && error.sourceName == file &&
            error.line == line && error.column == column && error.message == checked.errorMessage,
            "encoding in program: " + label);
        std::vector<std::uint8_t> image;
        Check(!Program::CompileImage(source, image, error, file, true) && image.empty() &&
            error.sourceName == file && error.line == line && error.column == column &&
            error.message == checked.errorMessage, "encoding in image: " + label);
    };
    const auto reject = [&](const std::string& source, int line, int column, const std::string& label) {
        checkError(source, line, column, label, "invalid UTF-8");
    };
    reject(bom + "// " + bad, 1, 4, "BOM and line comment");
    reject("/*\r\nx\r  " + bad + "*/", 3, 3, "block comment with mixed newlines");
    reject("string F(){\n  return \"a" + bad + "b\";\n}", 2, 12, "return value");
    reject("list<string> x=[\"" + bad + "\"];", 1, 18, "list element");
    reject("map<string,int> m={\"" + bad + "\":1};", 1, 21, "map key");
    reject(bom + "print(\"\xEA\xB0\x80" + bad + "\");", 1, 11, "UTF-8 byte column");
    reject("//\xC0\x80", 1, 3, "overlong sequence");
    reject("//\xED\xA0\x80", 1, 3, "surrogate");
    reject("//\xF4\x90\x80\x80", 1, 3, "above Unicode range");
    reject("//\xF0\x9F", 1, 3, "truncated sequence");
    reject("//\xE2 \xA1", 1, 3, "invalid continuation");
    reject("//\x80", 1, 3, "stray continuation");
    reject(std::string("\xFF\xFEx\0", 4), 1, 1, "UTF-16 LE");
    reject(std::string("\xFE\xFF\0x", 4), 1, 1, "UTF-16 BE");
    const std::string nul(1, '\0');
    const char* nulError = "NUL character is not allowed in source";
    checkError(nul, 1, 1, "first byte", nulError);
    checkError(bom + "int x=1; // a" + nul + " x=2;\nprint(x);", 1, 14, "code after NUL in comment", nulError);
    checkError("/*\r\nx\r  " + nul + "*/", 3, 3, "NUL in block comment", nulError);
    checkError("string g() { return \"a" + nul + "b\"; }", 1, 23, "NUL in unused function", nulError);
    checkError("print(\"a" + nul + "b\");", 1, 9, "NUL in string", nulError);
    checkError("print(1);" + nul, 1, 10, "trailing NUL", nulError);
    checkError(bom + "// \xEA\xB0\x80" + nul + bad, 1, 7, "NUL before malformed UTF-8", nulError);
    reject("// " + bad + nul, 1, 4, "malformed UTF-8 before NUL");
    for (bool withBom : {false, true})
    {
        const std::string text = "\xEA\xB0\x80\xF0\x9F\x9A\x80";
        const std::string source = (withBom ? bom : "") + "// " + text +
            "\nexport string Read(){return \"" + text + "\";}";
        std::vector<std::uint8_t> image;
        Error error;
        Check(Program::CompileImage(source, image, error, file), "compile valid UTF-8: " + error.message);
        auto program = Program::LoadImage(image, error);
        Check(program && program->Call("Read").value.asString() == text, "UTF-8 survives the image round trip");
    }
    CompileOptions options;
    options.defines.emplace_back("TEXT", CompileDefineKind::String, "\"" + bad + "\"");
    Error error;
    Check(!Program::Compile("export string Read(){return TEXT;}", error, file, false, options) &&
        error.message.find("invalid UTF-8") != std::string::npos, "reject invalid UTF-8 in define text");
    options.defines[0].text = "\"a" + nul + "b\"";
    Check(!Program::Compile("export string Read(){return TEXT;}", error, file, false, options) &&
        error.message.find(nulError) != std::string::npos, "reject NUL in define text");
}

void CollectionDiagnostics()
{
    const auto reject = [](const std::string& source, int line, int column, const std::string& message) {
        NeoCore::StaticCompileResult result;
        Check(!NeoCore::CompileStaticSource(source, result) && result.errorLine == line &&
            result.errorColumn == column && result.errorMessage == message, "collection diagnostic: " + source);
        CompareDiagnostics("collection diagnostic in both modes: " + source, source, 1, 100, nullptr, {line});
    };
    reject("array<string> a;", 1, 7, "array elements must be non-null int, float, bool, enum, or vector types");
    reject("array32<bool> a;", 1, 9, "array32 elements must be non-null int or float types");
    reject("map<Quaternion,int> m={};", 1, 5, "map keys must be int, enum or string");
    reject("map<string,void> m;", 1, 12, "map values must have a value type");
    reject("set<Vector2> s;", 1, 5, "set elements must be int, enum or string");
    reject("import system;list<float> v=[1.5];\nsystem.set(v);", 2, 8, "set elements must be int, enum or string");
}

void StreamedDiagnostics()
{
    const std::string defaults = "int total=missingGlobal;\nvoid Default(int step=1){}\n"
        "void Move(){int x=missingOne;}\nvoid Stop(){int y=missingTwo;}";
    CompareDiagnostics("unrelated defaults keep body diagnostics",defaults,3);
    CompareDiagnostics("layout error preserves skipped scalar body",
        "void V(){Vector2 p=Vector2(1,2);p.x=bad;}\nvoid Other(){int x=unknown;}",2);
    CompareDiagnostics("a write pass retains independent body errors",
        "int x=missing;\nvoid F(){Vector2 p=Vector2(1,2);p.x=bad;}",2);
    CompareDiagnostics("diagnostic limit across deferred bodies",defaults,2,2);
    CompareDiagnostics("diagnostic limit during declarations",defaults,1,1);
    CompareDiagnostics("default argument and invalid body",
        "int total=missingGlobal;\nvoid Move(int step=1){int x=missingOne;}",2);
    CompareDiagnostics("invalid default does not hide a later function",
        "void A(int n=bad){}\nvoid B(){int x=unknown;}",2);
    CompareDiagnostics("missing struct name preserves following types",
        "struct {int a;};\nstruct A{int n;};\nstruct B{int x;};\nA a;\nB b;",1);
    CompareDiagnostics("unmatched closing brace preserves following types",
        "int F(){return 1;}}\nstruct S{int a;};\nenum E{A};\nint P(){S s=S(1);E e=E.A;return s.a;}",1);
    CompareDiagnostics("missing enum name preserves following types",
        "enum { A,B };\nstruct Good{int n;};\nGood ok;",1);
    CompareDiagnostics("duplicate function with nested syntax error",
        "void F(){}\nvoid F(){if(true){int x=;}}",2);
    CompareDiagnostics("signature conflicts with type",
        "struct F{int x;};\nvoid F(){int x=;}",2);
    CompareDiagnostics("duplicate parameter with syntax error",
        "void F(int n,int n){int x=;}",2);
    CompareDiagnostics("invalid declaration skips semantic checks",
        "void F(){}\nvoid F(){int x=unknown;}",1);
    CompareDiagnostics("invalid if condition keeps syntax errors in every branch",
        "void F(){\nif(a){\nint x=;\n}\nelse if(b){\nint x=;\n}\nelse{\nint x=;\n}\n}",4);
    CompareDiagnostics("invalid else-if condition keeps the checked branch",
        "void F(){\nif(true){\nint x=;\nint y=bad;\n}\nelse if(b){\nint x=;\nint y=bad;\n}\n}",4);
    CompareDiagnostics("invalid loop headers keep body syntax errors",
        "void F(){\nwhile(a){\nint x=;\nif(true){\nint y=;\n}\n}\n"
        "for(int i in 0,b){\nint x=;\n}\nforeach(int v in c){\nint x=;\n}\n}",7);
    CompareDiagnostics("switch errors keep syntax errors in later clauses",
        "void F(int n){\nswitch(n){\ncase 1:{\nint x=;\n}\ncase bad:{\nint y=;\n}\ndefault:\nif(true){\nint z=;\n}\n}\n}",4);
    const std::string brokenSwitch =
        "void F(int n){\nswitch(n){\ncase 1:{int x=;}\ncase 2 break;\n}\nint z=missing;\n}";
    CompareDiagnostics("malformed case preserves syntax in earlier blocks and resumes after switch",
        brokenSwitch,3,100,nullptr,{3,4,6});
    CompareDiagnostics("malformed case with a single diagnostic",brokenSwitch,1,1,nullptr,{3});
    CompareDiagnostics("nested switch preserves preceding branches",
        "void F(int n){\nswitch(n){case 1:\nif(true){int x=;}\nelse{int y=;}\ncase : break;}\n}",
        3,100,nullptr,{3,4,5});
    CompareDiagnostics("invalid header reports syntax but not semantic errors in its block",
        "void F(){\nif(a){\nint x=bad;\n}\nint y=unknown;\n}",2);
    CompareDiagnostics("invalid header in a body checked twice",
        "void F(){\nVector2 p=Vector2(1,2);\np.x=3;\nif(a){\nint x=;\n}\n}",2);
    CompareDiagnostics("diagnostic limit inside a skipped block",
        "void F(){\nif(a){\nint x=;\nint y=;\nint z=;\n}\n}",4,4);
    const std::string capped = "void F(){\nif(bad){\nint x=;\nint y=;\n}\n}";
    CompareDiagnostics("syntax fills a partial diagnostic limit",capped,2,2,nullptr,{3,4});
    CompareDiagnostics("syntax precedes the first type error",capped,1,1,nullptr,{3});
    CompareDiagnostics("later syntax precedes type errors across functions",
        "void F(){int x=a;int y=b;}\nvoid G(){int z=;}",2,2,nullptr,{1,2});
    CompareDiagnostics("layout errors do not displace earlier skipped bodies",
        "void F(){int x=a;}\nvoid G(){Vector2 p=bad;}\nint x=unknown;",2,2,nullptr,{1,2});
    CompareDiagnostics("syntax in a deferred function precedes later global syntax",
        "void F(){int x=;}\nint g=;",1,1,nullptr,{1});
}

void FunctionSyntaxDiagnostics()
{
    const std::string broken = "int Add(int a,int b){\nreturn a+;\n}\n";
    CompareDiagnostics("incomplete return reports only the syntax error",broken,1,100,nullptr,{2});
    CompareDiagnostics("an invalid return inside a branch does not imply fallthrough",
        "int F(bool b){\nif(b){return 1;}else{return 2+;}\n}",1,100,nullptr,{2});
    CompareDiagnostics("syntax recovery still checks later statements in the body",
        "int F(){\nint x=;\nint y=unknown;\n}",2,100,nullptr,{2,3});
    CompareDiagnostics("a different function still requires a return at the diagnostic limit",
        broken+"int Missing(int n){if(n>0)return n;}",2,2,nullptr,{2,4});
    CompareDiagnostics("a valid empty statement does not satisfy the return requirement",
        "int Missing(){;}",1,100,nullptr,{1});
}

void LambdaDiagnostics()
{
    const std::string grade = "fn(int)->int grade=fn(int score)->int{\n";
    const std::string broken = grade+"return score+;\n};\n";
    CompareDiagnostics("incomplete lambda return reports only the syntax error",
        broken,1,100,nullptr,{2});
    CompareDiagnostics("a lambda parsed within a streamed statement keeps later errors",
        "void F(){\n"+broken+"int x=unknown;\n}",2,2,nullptr,{3,5});
    CompareDiagnostics("a broken lambda does not hide a missing return in the next lambda",
        broken+"fn()->int other=fn()->int{};",2,100,nullptr,{2,4});
    CompareDiagnostics("a nested lambda keeps its own syntax diagnostic",
        "fn()->int outer=fn()->int{\n"+broken+"return 0;};",1,100,nullptr,{3});

    const std::string condition = "if(score>bad){return 1;}else{return 2;}\n";
    const std::string selector = "switch(bad){case 1:return 1;default:return 2;}\n";
    CompareDiagnostics("lambda condition reports only the unknown name",
        grade+condition+"};",1,100,nullptr,{2});
    CompareDiagnostics("lambda switch reports only the unknown selector",
        grade+selector+"};",1,100,nullptr,{2});
    CompareDiagnostics("lambda recovery leaves room for the next error",
        "void F(){\n"+grade+condition+"};\nint x=missing;}",2,2,nullptr,{3,5});
    CompareDiagnostics("an earlier error does not hide a genuine missing lambda return",
        "int x=missing;\n"+grade+"if(score>0)return 1;};",2,100,nullptr,{1,2});

    NeoCore::Error error;
    auto program=NeoCore::Program::Compile(broken,error);
    Check(!program && error.diagnostics.size()==1 && error.line==2 && error.message=="expected an expression",
        "the incomplete return is the primary lambda diagnostic");
    program=NeoCore::Program::Compile(grade+condition+"};",error);
    Check(!program && error.diagnostics.size()==1 && error.line==2 && error.message=="unknown variable 'bad'",
        "the unknown name is the primary lambda diagnostic");
    program=NeoCore::Program::Compile(grade+"if(score>0)return 1;};",error);
    Check(!program && error.diagnostics.size()==1 && error.message=="not all anonymous function paths return a value",
        "a lambda with a missing branch still requires a return");
}

void TargetDiagnostics()
{
    using namespace NeoCore;
    HostSchema schema;
    std::string error;
    const TypeId root=schema.AddObject("Entity");
    const TypeId item=schema.AddObject("Item",root);
    schema.AddObject("Gem",item);
    schema.AddObject("Rock",root);
    schema.AddGlobal("this",root);
    schema.AddProperty(item,"Weight",schema.Types().Int());
    Check(schema.Prepare(error),"prepare target schema: "+error);
    CompareDiagnostics("unknown target keeps independent errors",
        "target Wrong;\nint g=missing;\nvoid F(){\nint x=;\nint y=unknown;\n}",4,100,&schema);
    CompareDiagnostics("unknown target without a host",
        "target Wrong;\nint g=;\nvoid F(int n=1){\nint x=;\nint y=unknown;\n}",4);
    CompareDiagnostics("duplicate target keeps independent errors",
        "target Item;\ntarget Rock;\nvoid F(){\nint x=unknown;\n}",2,100,&schema);
    CompareDiagnostics("invalid target does not report members of this",
        "target Wrong;\nvoid F(){\nint a=this.Weight;\nif(this.Weight>1){\nint x=;\n}\n}",2,100,&schema);
    const std::string returns = "target Wrong;\nint F(){if(this==null)return 1;else return 2;}";
    CompareDiagnostics("invalid target does not invent missing returns",returns,1,100,&schema,{1});
    CompareDiagnostics("dependent control flow does not consume the diagnostic limit",
        returns+"\nint x=unknown;",2,2,&schema,{1,3});
    CompareDiagnostics("invalid target in a returning lambda",
        "target Wrong;\nvoid F(){fn()->int f=fn()->int{if(this.Weight>0)return 1;else return 2;};}",
        1,100,&schema,{1});
    CompareDiagnostics("invalid target in a returning switch",
        "target Wrong;\nint F(){switch(this.Weight){case 1:return 1;default:return 2;}}",
        1,100,&schema,{1});
    CompareDiagnostics("invalid target keeps an unrelated missing return",
        returns+"\nint G(){int v=1;}",2,100,&schema,{1,3});
    CompareDiagnostics("invalid target without this does not flood the limit",
        "target Wrong;\nvoid F(){int a=this.x;int b=this.y;}\nint z=unknown;",2,2,nullptr,{1,3});
    CompareDiagnostics("valid target still checks members of this",
        "target Rock;\nvoid F(){\nint a=this.Weight;\n}",1,100,&schema);
    CompareDiagnostics("diagnostic limit at an invalid target",
        "target Wrong;\nint g=missing;",1,1,&schema);
}
}
int main()
{
    using namespace NeoCore;
    SourceEncoding();
    StreamedDiagnostics();
    FunctionSyntaxDiagnostics();
    LambdaDiagnostics();
    TargetDiagnostics();
    CollectionDiagnostics();
    const std::string source="void First(){\nint a=\"wrong\";\nfloat b=false;\na+1;\n}\nvoid Second(){\nmissing();\nint c=true;\n}\n";
    StaticCompileResult result;
    Check(!CompileStaticSource(source,result),"reject invalid program");
    std::set<int> lines;for(const auto& error:result.diagnostics)lines.insert(error.line);
    Check(lines.count(2) && lines.count(3) && lines.count(7) && lines.count(8),"collect independent errors across statements and functions");
    Check(!lines.count(4),"suppress a dependent use of a failed declaration");
    Check(result.loweredSource.empty() && result.typedIR.nodes.empty(),"invalid program has no executable output");
    Check(!CompileStaticSource(source,result,nullptr,nullptr,2) && result.diagnostics.size()==2 && result.diagnosticsTruncated,"diagnostic cap stops recovery");
    Check(!CompileStaticSource("void F(){int a=;int b=;int c=true;}void G(){int d=false;}",result) && result.diagnostics.size()>=4,"recover syntax and type errors in independent statements");
    Error error;CompileOptions options;
    options.moduleLoader=[](const std::string& name,const std::string&,ModuleSource& out,Error&){
        out.sourceName=name+".nc";out.source="public void F(){\nint x=\"bad\";\nfloat y=false;\n}";return true;
    };
    auto program=Program::Compile("import one;import two;int bad=true;",error,"root.nc",false,options);
    Check(!program && error.diagnostics.size()>=5,"C++ API returns diagnostics from the complete import bundle");
    std::set<std::string> files;for(const auto& item:error.diagnostics)files.insert(item.sourceName);
    Check(files.count("one.nc") && files.count("two.nc") && files.count("root.nc"),"diagnostics retain original module files");
    Check(!error.ok() && error.message==error.diagnostics.front().message,"legacy Error keeps the first diagnostic");
    options.moduleLoader=[](const std::string&,const std::string&,ModuleSource&,Error&){return false;};
    program=Program::Compile("import missing1;import missing2;",error,"root.nc",false,options);
    Check(!program && error.diagnostics.size()==2,"report independent missing imports together");
    options.diagnosticLimit=2;
    program=Program::Compile("void F(int n){\nswitch(n){\ncase 1:{int x=;}\ncase 2 break;}\n}",
        error,"switch.nc",false,options);
    Check(!program && error.diagnostics.size()==2 && error.line==3 && error.column==15 &&
        error.diagnostics[1].line==4 && error.diagnostics[1].column==8,
        "public compiler preserves earlier switch syntax and the primary diagnostic");
    program=Program::Compile("void F(){\nif(bad){\nint x=;\nint y=;\n}\n}",error,"limit.nc",false,options);
    Check(!program && error.diagnostics.size()==2 && error.line==3 && error.diagnostics[1].line==4,
        "public compiler fills the diagnostic limit in parser order");
    options.diagnosticLimit=1;
    program=Program::Compile("import missing1;import missing2;",error,"root.nc",false,options);
    Check(!program && error.diagnostics.size()==1,"module diagnostics respect the configured limit");
    std::printf("NeoCore diagnostics: %d checks, %d failures\n",checks,failures);
    return failures?1:0;
}
