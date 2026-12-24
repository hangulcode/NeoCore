#include "NeoCoreHost.h"
#include "NeoCoreModules.h"
#include <cstdio>
#include <stdexcept>

namespace {
int checks = 0;
void Require(bool value, const std::string& label) {
    ++checks; if (!value) throw std::runtime_error(label);
}
std::string FrameLine(const NeoCore::RuntimeStackFrame& frame) {
    return "\n  "+frame.functionName+" at "+frame.sourceName+":"+std::to_string(frame.line)+" [IP("+std::to_string(frame.instruction)+")]";
}
void Test(bool image, bool debug) {
    NeoCore::CompileOptions options;
    options.moduleLoader = [](const std::string&, const std::string&, NeoCore::ModuleSource& source, NeoCore::Error&) {
        source.sourceName = "leaf.nc";
        source.source = "public int Leaf(){\n int z=0;\n return 7/z;\n}\npublic int Middle(){\n return Leaf();\n}\n";
        return true;
    };
    NeoCore::Error error;
    const std::string imageSource = "import leaf;\nexport int Root(){\n return leaf.Middle();\n}\n"
        "export int Recovery(){return 1;}\n";
    auto program = NeoCore::Program::Compile(imageSource, error, "root.nc", debug, options);
    Require(program != nullptr, "compile: " + error.message);
    if (image) {
        std::vector<std::uint8_t> bytes;
        Require(NeoCore::Program::CompileImage(imageSource, bytes, error, "root.nc", debug, options), "save image");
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
    const auto endsWith=[](const std::string& text,const std::string& tail){
        return text.size()>=tail.size() && text.compare(text.size()-tail.size(),tail.size(),tail)==0;
    };
    const auto countLines=[](const std::string& text,const std::string& word)->int{
        int count=0;
        for(std::size_t at=text.find(word);at!=std::string::npos;at=text.find(word,at+1))++count;
        return count;
    };
    const std::string snapshotMarker="\n  ... middle frames omitted"+FrameLine(result.error.stackTrace.back());
    Require(result.error.message.size()<=1023 && endsWith(result.error.message,snapshotMarker),
        "truncated snapshot text ends with the entry frame: "+result.error.message);
    result=program->Call("Mid");
    const auto& frames=result.error.stackTrace;
    Require(!result.ok() && !result.error.stackTruncated && frames.size()==42 && frames.back().functionName=="Mid","complete snapshot");
    const int shown=countLines(result.error.message,"\n  Deep at ");
    const std::string marker="\n  ... "+std::to_string(frames.size()-1-shown)+" frames omitted"+FrameLine(frames.back());
    Require(result.error.message.size()<=1023 && shown>0 && shown<41 && endsWith(result.error.message,marker),
        "long stack text keeps whole inner frames, the omitted count and the entry frame: "+result.error.message);
    // 다 들어가는 스택 글에는 생략 표시가 없다.
    result=program->Call("Shallow");
    Require(!result.ok() && result.error.stackTrace.size()==4 && result.error.message.find("omitted")==std::string::npos
        && countLines(result.error.message,"\n  Deep at ")==3 && endsWith(result.error.message,FrameLine(result.error.stackTrace.back())),
        "short stack text is complete: "+result.error.message);
    Require(program->Call("Good").error.stackTrace.empty(),"success has no stale stack");
    Require(program->Call("Wait").suspended(),"wait suspends");
    result=program->Resume();
    Require(!result.ok() && result.error.line==3 && !result.error.stackTruncated && result.error.stackTrace.size()==2,"resume failure owns fresh stack");
}

void SnapshotGap() {
    // 이름이 짧아 앞 32개를 다 출력하고도 공간이 남는다. 실제 호출은 번호가 하나씩 증가한다.
    std::string source = "int A0(){int z=0;return 1/z;}\n";
    for (int i=1; i<=100; ++i) {
        if (i==100) source += "export ";
        source += "int A"+std::to_string(i)+"(){return A"+std::to_string(i-1)+"();}\n";
    }
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(source, error, "a", true);
    Require(program!=nullptr, "compile distinct stack: "+error.message);
    const auto result = program->Call("A100");
    const auto& frames = result.error.stackTrace;
    Require(!result.ok() && result.error.stackTruncated && frames.size()==64
        && frames[31].functionName=="A31" && frames[32].functionName=="A69", "expected gap in captured call chain");
    const std::string marker = "\n  ... middle frames omitted";
    const auto begin = result.error.message.find(NeoCore::CallStackHeading);
    const auto gap = result.error.message.find(marker);
    Require(begin!=std::string::npos && gap!=std::string::npos, "stack heading and omission marker");
    std::string head = NeoCore::CallStackHeading;
    for (std::size_t i=0; i<32; ++i) head += FrameLine(frames[i]);
    Require(result.error.message.substr(begin, gap-begin)==head, "marker follows the last contiguous inner frame");
    // 표시한 바깥 프레임들도 실제 진입 프레임까지 연속이어야 한다.
    std::string tail;
    const auto afterGap = gap+marker.size();
    for (std::size_t i=frames.size(); i>32 && tail.size()<result.error.message.size()-afterGap; --i)
        tail = FrameLine(frames[i-1])+tail;
    Require(!tail.empty() && result.error.message.substr(afterGap)==tail, "contiguous outer frames after omission");
}

void WholeFrameLines() {
    // 첫 줄은 들어가지만 긴 외부 프레임을 예약할 수 없는 오류다. 중간 프레임은 한 글자도 쓰지 않고,
    // 빠진 프레임이 있다는 표시 한 줄로 끝나야 한다.
    const std::string key(840, 'k'), middle(190, 'M'), entry(220, 'R');
    const std::string source = "int I(){map<string,int> m={};return m[\""+key+"\"];}\n"
        "int "+middle+"(int n){if(n>0)return "+middle+"(n-1);return I();}\n"
        "export int "+entry+"(int n){return "+middle+"(n);}\nexport int R(int n){return "+middle+"(n);}";
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(source, error, "a", true);
    Require(program!=nullptr, "compile long frame: "+error.message);
    const auto result = program->Call(entry, {NeoCore::Scalar::Int(0)});
    const auto& frames = result.error.stackTrace;
    Require(!result.ok() && frames.size()==3 && !result.error.stackTruncated, "three frames for long reason");
    const std::string first = FrameLine(frames.front());
    const auto begin = result.error.message.find(NeoCore::CallStackHeading);
    const auto omitted=[](std::size_t count){ return "\n  ... "+std::to_string(count)+" frames omitted"; };
    Require(begin!=std::string::npos && result.error.message.substr(begin)==NeoCore::CallStackHeading+first+omitted(2),
        "long reason retains a whole inner frame and marks the omitted ones: "+result.error.message);

    // 기본 LF와 Windows CRLF 양쪽에서 한 바이트 부족한 경우와 정확히 맞는 경우를 구별한다.
    const auto render=[](const NeoCore::Error& stack, std::size_t capacity, std::size_t cr)->std::string{
        std::vector<char> buffer(capacity+1);
        NeoCore::AppendCallStack(buffer.data(), capacity, 0, stack, cr);
        return std::string(buffer.data());
    };
    // 프레임이 둘뿐이면 정확히 맞을 때 표시 없이 전부 나온다. 한 바이트가 모자라면 둘째 줄을 쪼개지 않고 표시로 바꾼다.
    NeoCore::Error two = result.error;
    two.stackTrace.resize(2);
    const std::string pair = first+FrameLine(frames[1]);
    for (std::size_t cr : {0u,1u}) {
        const auto capacity = pair.size()+2*cr+1;
        Require(render(two, capacity, cr)==pair, "second frame fits exactly including line endings");
        Require(render(two, capacity-1, cr)==first+omitted(1), "do not split the second frame at the wire byte limit");
    }
    // 두 줄을 함께 담지 못하면 실제 오류가 난 프레임을 남긴다.
    Require(first.size()<omitted(3).size(), "the first frame is shorter than the marker line");
    NeoCore::Error longFrames;
    longFrames.stackTrace.assign(frames.begin()+1, frames.end());
    for (std::size_t cr : {0u,1u}) {
        const auto capacity = first.size()+omitted(2).size()+2*cr+1;
        Require(render(result.error, capacity, cr)==first+omitted(2), "inner frame and marker fit exactly");
        Require(render(result.error, capacity-1, cr)==first, "the innermost frame wins when the marker cannot fit beside it");
        Require(render(result.error, omitted(3).size()+cr, cr)==first, "no marker when its line cannot fit");
        Require(render(longFrames, omitted(2).size()+cr+1, cr)==omitted(2), "a marker still fits when no frame does");
    }

    const auto ten = program->Call(entry, {NeoCore::Scalar::Int(7)});
    const auto eleven = program->Call("R", {NeoCore::Scalar::Int(8)});
    Require(ten.error.stackTrace.size()==10 && eleven.error.stackTrace.size()==11, "exact frame counts at the decimal boundary");
    const std::string last = FrameLine(eleven.error.stackTrace.back());
    for (std::size_t cr : {0u,1u}) {
        // 첫 프레임을 넣으면 끝 표시의 개수가 10에서 9로 줄어 한 바이트가 생긴다.
        const auto suffix = first.size()+omitted(9).size()+2*cr+1;
        Require(render(ten.error, suffix, cr)==first+omitted(9), "terminal count shrinks from ten to nine at the exact limit");
        Require(render(ten.error, suffix-1, cr)==first, "one byte below the terminal count boundary keeps the fault");
        // 짧은 진입 프레임도 남기는 경우에는 가운데 표시의 개수가 같은 경계를 지난다.
        const auto bothEnds = suffix+last.size()+cr;
        Require(render(eleven.error, bothEnds, cr)==first+omitted(9)+last, "middle count shrinks from ten to nine at the exact limit");
        Require(render(eleven.error, bothEnds-1, cr)==first+omitted(10), "one byte below the middle count boundary keeps the fault");
    }

    // 실제 64프레임 스냅샷에서 진입 프레임이 너무 길면 빠진 수를 추측하지 않는다.
    const auto deep = program->Call(entry, {NeoCore::Scalar::Int(80)});
    const auto deepHeading = deep.error.message.find(NeoCore::CallStackHeading);
    Require(deep.error.stackTruncated && deep.error.stackTrace.size()==64 && deepHeading!=std::string::npos,
        "deep stack with a long error reason");
    Require(deep.error.message.substr(deepHeading)==NeoCore::CallStackHeading+first+"\n  ... remaining frames omitted",
        "deep stack retains the fault and an uncounted terminal marker");
}
}
int main() { try { for(bool debug:{false,true})for(bool image:{false,true})Test(image,debug);Host();Retention();SnapshotGap();WholeFrameLines();std::printf("diagnostics regression: %d checks passed\n",checks);return 0; }
catch(const std::exception& e){std::fprintf(stderr,"FAIL: %s\n",e.what());return 1;} }
