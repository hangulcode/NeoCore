#include "NeoCore.h"
#include "NeoTime.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>

namespace
{
int checks=0;
void Check(bool condition,const std::string& label)
{
    ++checks;
    if(!condition) throw std::runtime_error(label);
}

#ifndef __EMSCRIPTEN__
void SetZone(const char* zone)
{
#ifdef _WIN32
    Check(_putenv_s("TZ",zone?zone:"")==0,"set test timezone");
    _tzset();
#else
    Check((zone?setenv("TZ",zone,1):unsetenv("TZ"))==0,"set test timezone");
    tzset();
#endif
}

struct ZoneScope
{
    bool existed;
    std::string original;
    ZoneScope():existed(std::getenv("TZ")!=nullptr),original(existed?std::getenv("TZ"):"") {}
    ~ZoneScope()
    {
#ifdef _WIN32
        _putenv_s("TZ",existed?original.c_str():"");
        _tzset();
#else
        if(existed) setenv("TZ",original.c_str(),1); else unsetenv("TZ");
        tzset();
#endif
    }
};
#endif

void Text(NeoCore::Program& program,const char* function,std::int64_t time,const char* expected)
{
    const auto result=program.Call(function,{NeoCore::Scalar::Int(time)});
    Check(result.ok() && result.value.kind()==NeoCore::Scalar::Kind::String && result.value.asString()==expected,
        std::string(function)+": "+result.error.message+(result.ok()?" got "+result.value.asString():""));
}

double Seconds(const NeoCore::Result& result)
{
    Check(result.ok() && !result.suspended() && result.value.kind()==NeoCore::Scalar::Kind::Float,
        "expected elapsed seconds: "+result.error.message);
    return result.value.asFloat();
}

// 32비트 마이크로초와 밀리초의 경계, 그리고 60일 뒤에도 초의 소수 부분까지 유지한다.
void CheckLongIntervals()
{
    using namespace std::chrono;
    const std::int64_t ticks=(std::numeric_limits<std::int32_t>::max)();
    using NeoScript::TimeLibrary::RemainingSleepMilliseconds;
    Check(RemainingSleepMilliseconds(1000, milliseconds(0)) == 1000 &&
          RemainingSleepMilliseconds(1000, milliseconds(999)) == 1 &&
          RemainingSleepMilliseconds(1000, milliseconds(1000)) == 0, "sleep deadline boundary");
    for (const auto elapsed : {milliseconds(ticks), milliseconds(ticks+1),
            milliseconds(40LL*86400000), milliseconds(50LL*86400000)})
        Check(RemainingSleepMilliseconds(1000, elapsed) == 0, "long suspension exhausts sleep");
    for (const auto elapsed : {microseconds(ticks),microseconds(ticks+1),
            microseconds(ticks*1000),microseconds((ticks+1)*1000),microseconds(5184000123456LL)})
    {
        const auto duration=duration_cast<steady_clock::duration>(elapsed);
        const double actual=NeoScript::TimeLibrary::ElapsedSeconds(duration);
        Check(std::abs(actual-elapsed.count()/1000000.0)<1e-8,"long monotonic interval in fractional seconds");
    }
}

void CheckClock()
{
    using Clock = std::chrono::steady_clock;
    NeoCore::Error error;
    const std::string source =
        "import system;\n"
        "export float ReadClock(){return system.clock();}\n"
        "export float Wait(){float start=system.clock(); sleep(0); return system.clock()-start;}\n";
    auto program=NeoCore::Program::Compile(source,error,"clock.nc",false);
    Check(bool(program),"compile clock: "+error.message);

    // 첫 호출 전의 대기는 포함하지 않는다. 실행 도중 선점돼도 호스트에서 잰 구간 안에는 들어온다.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto before=Clock::now();
    const double first=Seconds(program->Call("ReadClock"));
    const auto after=Clock::now();
    Check(first>=0 && first<=std::chrono::duration<double>(after-before).count(),
        "system.clock must start at the first call");

    Check(program->Call("Wait").suspended(),"pause clock script");
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    auto peer=program->CreateInstance(error);
    Check(bool(peer),"create clock peer: "+error.message);
    const double shared=Seconds(peer->Call("ReadClock"));
    const double waited=Seconds(program->Resume());
    Check(shared-first>=0.025 && waited>=0.025,"clock must include idle time across instances and suspension");
    Check(program->Reset(error),"reset clock instance: "+error.message);
    const double reset=Seconds(program->Call("ReadClock"));
    Check(reset>=shared,"reset must preserve the clock origin");

    std::vector<std::uint8_t> image;
    Check(NeoCore::Program::CompileImage(source,image,error,"clock.nc",true),"compile clock image");
    auto loaded=NeoCore::Program::LoadImage(image,error);
    Check(bool(loaded),"load clock image: "+error.message);
    const double last=Seconds(loaded->Call("ReadClock"));
    Check(last>=reset && last<=std::chrono::duration<double>(Clock::now()-before).count(),
        "independent runtimes must share the same clock in seconds");
}

void Run(bool debug)
{
    NeoCore::Error error;
    const std::string imageSource = "import system;\n"
        "export string Local(int seconds){return system.date(\"%Y-%m-%d %H:%M:%S\",seconds);}\n"
        "export string Utc(int seconds){return system.utc_date(\"%Y-%m-%d %H:%M:%S\",seconds);}\n"
        "export string Format(string format,int seconds){return system.date(format,seconds);}\n"
        "export string Universal(string format,int seconds){return system.utc_date(format,seconds);}\n";
    auto program=NeoCore::Program::Compile(
        imageSource,
        error,"local-date.nc",debug);
    Check(bool(program),"compile local date: "+error.message);
    std::vector<std::uint8_t> image;
    Check(NeoCore::Program::CompileImage(imageSource, image, error, "local-date.nc", debug),"save date image");
    for(int pass=0;pass<2;++pass)
    {
        if(pass) program=NeoCore::Program::LoadImage(image,error);
        Check(bool(program),"load date image: "+error.message);
#ifndef __EMSCRIPTEN__
        SetZone("UTC0");
        Text(*program,"Local",1704067200,"2024-01-01 00:00:00");
        Text(*program,"Utc",1704067200,"2024-01-01 00:00:00");
#ifdef _WIN32
        Text(*program,"Local",32503680000LL,"3000-01-01 00:00:00");
        Text(*program,"Local",32535215999LL,"3000-12-31 23:59:59");
        Check(!program->Call("Local",{NeoCore::Scalar::Int(32535216000LL)}).ok(),"first second of 3001 exceeds the Windows range");
#endif
        SetZone("PST8PDT");
#endif
        // WebAssembly에서는 CTest가 Node를 미국 서부 시간대로 시작한다.
        Text(*program,"Local",1704067200,"2023-12-31 16:00:00");
        Text(*program,"Local",1719792000,"2024-06-30 17:00:00");
        Text(*program,"Utc",1719792000,"2024-07-01 00:00:00");
        const auto utc=program->Call("Universal",{NeoCore::Scalar::String("한글 %Y-%m-%d %H:%M:%S %% %z %Z"),NeoCore::Scalar::Int(-1)});
        Check(utc.ok() && utc.value.asString()=="한글 1969-12-31 23:59:59 % +0000 UTC","UTC directives preserve UTF-8 and bypass local zone");
        for(const char* name:{"Format","Universal"})
        {
            const std::string prefix=std::string(72,'x')+"년";
            const auto exact=program->Call(name,{NeoCore::Scalar::String(prefix+"%Y"),NeoCore::Scalar::Int(1719792000)});
            Check(exact.ok() && exact.value.asString()==prefix+"2024","79 UTF-8 bytes including directive");
            const auto tooLong=program->Call(name,{NeoCore::Scalar::String(prefix+"x%Y"),NeoCore::Scalar::Int(1719792000)});
            Check(!tooLong.ok() && tooLong.error.message.find("output exceeds 79 bytes")!=std::string::npos,
                "80 UTF-8 bytes rejected at directive");
        }
        const auto badUtc=program->Call("Universal",{NeoCore::Scalar::String("%Q"),NeoCore::Scalar::Int(0)});
        Check(!badUtc.ok() && badUtc.error.message.find("invalid system.utc_date format")!=std::string::npos &&
            (!debug || badUtc.error.line==5),"invalid UTC format reports an error at the caller");
        const auto empty=program->Call("Format",{NeoCore::Scalar::String(""),NeoCore::Scalar::Int(0)});
        Check(empty.ok() && empty.value.asString().empty(),"empty local date format");
        const auto zone=program->Call("Format",{NeoCore::Scalar::String("%z %Z"),NeoCore::Scalar::Int(1704067200)});
        Check(zone.ok() && zone.value.asString().find("-0800")!=std::string::npos,"local format uses timestamp timezone offset");
        for(const std::string& format:{std::string("%Q"),std::string(80,'x'),std::string("a\0b",3)})
        {
            const auto failed=program->Call("Format",{NeoCore::Scalar::String(format),NeoCore::Scalar::Int(0)});
            Check(!failed.ok() && failed.error.message.find("invalid system.date format")!=std::string::npos &&
                (!debug || failed.error.line==4),"invalid local format reports a runtime error at the caller");
        }
        for(std::int64_t seconds:{(std::numeric_limits<std::int64_t>::min)(),(std::numeric_limits<std::int64_t>::max)()})
        {
            const auto failed=program->Call("Local",{NeoCore::Scalar::Int(seconds)});
            Check(!failed.ok() && failed.error.message.find("outside the host local calendar range")!=std::string::npos,
                "wide timestamps fail before narrowing");
        }
    }
    for(const char* source:{"system.date(\"%Y\",0);","import system;system.date(\"%Y\");",
        "import system;system.date(1,0);","import system;system.date(\"%Y\",0.0);"})
        Check(!NeoCore::Program::Compile(source,error),"date signature is checked before execution");
}
}

int main()
{
#ifndef __EMSCRIPTEN__
    ZoneScope restore;
#endif
    try
    {
        CheckLongIntervals();
        CheckClock();
        Run(false);
        Run(true);
        std::printf("NeoCore time: %d checks passed\n",checks);
        return 0;
    }
    catch(const std::exception& failure)
    {
        std::fprintf(stderr,"NeoCore time: %s\n",failure.what());
        return 1;
    }
}
