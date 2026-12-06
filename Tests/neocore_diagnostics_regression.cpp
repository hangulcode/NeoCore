#include "NeoCoreHost.h"
#include <cstdio>
#include <stdexcept>

namespace {
int checks = 0;
void Require(bool value, const std::string& label) {
    ++checks; if (!value) throw std::runtime_error(label);
}
void Test(bool image, bool debug) {
    NeoCore::CompileOptions options;
    options.moduleLoader = [](const std::string&, const std::string&, NeoCore::ModuleSource& source, NeoCore::Error&) {
        source.sourceName = "leaf.nc";
        source.source = "public int Leaf(){\n int z=0;\n return 7/z;\n}\npublic int Middle(){\n return Leaf();\n}\n";
        return true;
    };
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile("import leaf;\nexport int Root(){\n return leaf.Middle();\n}\n"
        "export int Recovery(){return 1;}\n", error, "root.nc", debug, options);
    Require(program != nullptr, "compile: " + error.message);
    if (image) {
        std::vector<std::uint8_t> bytes;
        Require(program->SaveImage(bytes,error), "save image");
        program = NeoCore::Program::LoadImage(bytes,error);
        Require(program != nullptr, "load image: " + error.message);
    }
    auto failure = program->Call("Root");
    Require(!failure.ok(), "division fails");
    if (debug) Require(failure.error.sourceName=="leaf.nc" && failure.error.line==3, "root cause: " + failure.error.message);
    const auto& stack = failure.error.stackTrace;
    Require(stack.size()==3, "three user frames: " + failure.error.message);
    for (const auto& frame : stack) {
        const std::string location = (frame.sourceName.empty() ? "<unknown>" : frame.sourceName) + ":" + std::to_string(frame.line);
        Require(frame.instruction >= 0 && failure.error.message.find(frame.functionName + " at " + location +
            " [IP(" + std::to_string(frame.instruction) + ")]") != std::string::npos, "every frame prints its instruction");
        if (!debug) Require(frame.line==0, "non-debug instruction survives without a source line");
    }
    if (debug) {
        Require(stack[0].functionName.find("Leaf")!=std::string::npos && stack[0].sourceName=="leaf.nc" && stack[0].line==3, "leaf location");
        Require(stack[1].functionName.find("Middle")!=std::string::npos && stack[1].line==6, "middle call site");
        Require(stack[2].functionName=="Root" && stack[2].sourceName=="root.nc" && stack[2].line==3, "root call site");
    }
    Require(program->Call("Recovery").ok(), "recovery");
    Require(failure.error.stackTrace[0].line==(debug ? 3 : 0), "snapshot owns its values");
}
void Host() {
    NeoCore::HostSchema schema;
    const auto object = schema.AddObject("Counter");
    const auto method = schema.AddMethod(object,"Reenter",schema.Types().Int(),{});
    const auto target = schema.AddMethod(object,"Target",object,{});
    Require(schema.AddProperty(object,"Value",schema.Types().Int()),"property");
    Require(schema.AddGlobal("counter",object),"global");
    int alive=1;
    NeoCore::HostBindings bindings(schema,[](void* p,NeoCore::TypeId,NeoCore::ObjectHandle)->void* {return p;},&alive);
    Require(bindings.BindGlobal("counter",NeoCore::ObjectHandle(1)),"bind global");
    Require(bindings.Bind(method,[](NeoCore::HostCall& call){call.CallScript("Inner");call.ReturnInt(0);return true;}),"reenter");
    std::string hostMessage = "receiver failed";
    Require(bindings.Bind(target,[&](NeoCore::HostCall& call){call.Fail(hostMessage);return false;}),"target");
    const auto property = schema.FindProperty(object,"Value");
    bindings.Bind(property->getter,[](NeoCore::HostCall& call){call.ReturnInt(1);return true;});
    bindings.Bind(property->setter,[](NeoCore::HostCall&){return true;});
    NeoCore::Error error;
    auto program=NeoCore::Program::Compile(
        "export int Inner(){\n int z=0;return 1/z;\n}\n"
        "export int Outer(){\n return counter.Reenter();\n}\n"
        "export void Receiver(){\n counter.Target().Value =\n 2;\n}\n"
        "export void Compound(){\n counter.Target().Value +=\n 2;\n}\n",bindings,error,"host.nc",true);
    Require(program!=nullptr,"host compile: "+error.message);
    auto failure=program->Call("Outer");
    Require(!failure.ok() && failure.error.line==2,"inner cause retained");
    Require(failure.error.stackTrace.size()==2 && failure.error.stackTrace[0].functionName=="Inner"
        && failure.error.stackTrace[1].functionName=="Outer" && failure.error.stackTrace[1].line==5,
        "host reentry retains outer frame: "+failure.error.message);
    failure=program->Call("Receiver");
    Require(!failure.ok() && failure.error.line==8,"multiline receiver location: "+failure.error.message);
    failure=program->Call("Compound");
    Require(!failure.ok() && failure.error.line==12,"multiline compound receiver location: "+failure.error.message);
    for (int i=0; i<1000; ++i) hostMessage += u8"\ud55c";
    failure=program->Call("Receiver");
    const auto cut=failure.error.message.find("... : IP(");
    Require(!failure.ok() && failure.error.message.size()<=1023 && cut!=std::string::npos
        && cut>=15 && (cut-15)%3==0 && hostMessage.compare(0,cut,failure.error.message,0,cut)==0
        && failure.error.sourceName=="host.nc" && failure.error.line==8, "direct host error preserves UTF-8 and location");
}
void Retention() {
    NeoCore::Error error;
    auto program=NeoCore::Program::Compile(
        "export int Deep(int n){\n if(n>0)return Deep(n-1);\n int z=0;return 1/z;\n}\n"
        "export int Root(){return Deep(100);}\n"
        "export int Mid(){return Deep(40);}\n"
        "export int Shallow(){return Deep(2);}\n"
        "export int Wait(){sleep(0);return Deep(0);}\n"
        "export int Good(){return 42;}\n",error,"retention.nc",true);
    Require(program!=nullptr,"retention compile");
    auto result=program->Call("Root");
    Require(!result.ok() && result.error.stackTruncated && result.error.stackTrace.size()==64,"bounded recursion snapshot");
    Require(result.error.stackTrace.front().functionName=="Deep" && result.error.stackTrace.back().functionName=="Root","recursion preserves both ends");
    // 1 KiB 에 다 들어가지 않는 스택 글은 줄 중간에서 끊기지 않고, 생략 표시 뒤에 가장 바깥 프레임으로 끝난다.
    const auto rendered=[](const NeoCore::RuntimeStackFrame& frame){
        return "\n  "+frame.functionName+" at "+frame.sourceName+":"+std::to_string(frame.line)+" [IP("+std::to_string(frame.instruction)+")]";
    };
    const auto endsWith=[](const std::string& text,const std::string& tail){
        return text.size()>=tail.size() && text.compare(text.size()-tail.size(),tail.size(),tail)==0;
    };
    const auto countLines=[](const std::string& text,const std::string& word)->int{
        int count=0;
        for(std::size_t at=text.find(word);at!=std::string::npos;at=text.find(word,at+1))++count;
        return count;
    };
    const std::string snapshotMarker="\n  ... middle frames omitted"+rendered(result.error.stackTrace.back());
    Require(result.error.message.size()<=1023 && endsWith(result.error.message,snapshotMarker),
        "truncated snapshot text ends with the entry frame: "+result.error.message);
    result=program->Call("Mid");
    const auto& frames=result.error.stackTrace;
    Require(!result.ok() && !result.error.stackTruncated && frames.size()==42 && frames.back().functionName=="Mid","complete snapshot");
    const int shown=countLines(result.error.message,"\n  Deep at ");
    const std::string marker="\n  ... "+std::to_string(frames.size()-1-shown)+" frames omitted"+rendered(frames.back());
    Require(result.error.message.size()<=1023 && shown>0 && shown<41 && endsWith(result.error.message,marker),
        "long stack text keeps whole inner frames, the omitted count and the entry frame: "+result.error.message);
    // 다 들어가는 스택 글에는 생략 표시가 없다.
    result=program->Call("Shallow");
    Require(!result.ok() && result.error.stackTrace.size()==4 && result.error.message.find("omitted")==std::string::npos
        && countLines(result.error.message,"\n  Deep at ")==3 && endsWith(result.error.message,rendered(result.error.stackTrace.back())),
        "short stack text is complete: "+result.error.message);
    Require(program->Call("Good").error.stackTrace.empty(),"success has no stale stack");
    Require(program->Call("Wait").suspended(),"wait suspends");
    result=program->Resume();
    Require(!result.ok() && result.error.line==3 && !result.error.stackTruncated && result.error.stackTrace.size()==2,"resume failure owns fresh stack");
}
}
int main() { try { for(bool debug:{false,true})for(bool image:{false,true})Test(image,debug);Host();Retention();std::printf("diagnostics regression: %d checks passed\n",checks);return 0; }
catch(const std::exception& e){std::fprintf(stderr,"FAIL: %s\n",e.what());return 1;} }
