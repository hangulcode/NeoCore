#pragma once

#include "NeoProcessStorage.h"
#include "NeoCore.h"
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace NeoCore
{

// 디버그 파일 번호는 16비트이며 진입 파일이 0번이다.
const std::size_t MaxModuleSourceFiles = 1u << 16;

struct ModuleSourceColumn
{
    int generatedColumn = 1;
    int sourceColumn = 1;
    bool fixed = false;
};

// 줄 표의 원본 파일 이름. 같은 파일의 줄들이 문자열 하나를 나눠 가진다(줄마다 복사하지 않는다).
// 값처럼 복사할 수 있고 const std::string& 로 읽는다.
class ModuleSourceName
{
public:
    ModuleSourceName() {}
    ModuleSourceName(const std::string& text) : text_(std::make_shared<const std::string>(text)) {}
    operator const std::string&() const { return str(); }
    const std::string& str() const { return text_ ? *text_ : Empty(); }
    bool empty() const { return str().empty(); }

private:
    std::shared_ptr<const std::string> text_;
    static const std::string& Empty() { return NeoCoreInternal::ProcessConstant<std::string>(); }
};
inline bool operator==(const ModuleSourceName& a, const std::string& b) { return a.str() == b; }
inline bool operator==(const std::string& a, const ModuleSourceName& b) { return a == b.str(); }
inline bool operator!=(const ModuleSourceName& a, const std::string& b) { return a.str() != b; }
inline bool operator!=(const std::string& a, const ModuleSourceName& b) { return a != b.str(); }

struct ModuleSourceLine
{
    ModuleSourceName sourceName;
    int line = 1;
    // 진단을 원본 열로 변환할 때만 쓰는 바이트 위치와 항목 수다. 이미지에는 저장하지 않는다.
    std::uint32_t columnCount = 0;
    std::size_t firstColumn = 0;
};

struct ModuleBundle
{
    std::string source;
    // 실행용 파일 목록은 진입 파일부터 시작한다. 디버그 빌드에서는 첨자가 파일 번호다.
    std::vector<std::string> sourceFiles;
    std::vector<ModuleSourceLine> lines;
    // 모든 줄의 열 대응을 줄 순서대로 이어 둔다. 줄마다 따로 할당하지 않는다.
    std::vector<std::uint8_t> columns;
    void AppendColumn(const ModuleSourceColumn& column);
    ModuleSourceColumn ReadColumn(std::size_t& offset) const;
    std::map<std::string, std::string> symbolNames;
    // 소스에서 직접 만난 열거형만 정적 검사 단계로 넘긴다.
    std::vector<std::shared_ptr<const PreparedEnum>> usedEnums;
    // 이름 치환으로 길이가 달라진 토큰도 원래 파일·줄·열로 되돌린다. 위치가 합친 소스의 줄·열인 컴파일 오류에 쓴다.
    void Translate(Error& error) const;
    // 실행 중 오류는 디버그 정보가 이미 원래 파일과 그 안의 줄을 준다. 함수 이름과 호출 스택 글만 되돌린다.
    void TranslateRuntime(Error& error) const;
    std::string FrameName(const std::string& backendName) const;
    void Translate(Error& error, bool mergedLines) const;
};

// 변환된 오류 글에서 호출 스택 구간이 시작하는 표제. 그 뒤에 AppendCallStack 의 줄이 온다.
const char CallStackHeading[] = "\nCall stack (innermost first):";

// 오류의 호출 스택을 프레임마다 한 줄씩 buffer 에 덧붙이고 덧붙인 뒤의 길이를 돌려준다. capacity 는 NUL 을 포함한다.
// 전부 들어가지 않으면 줄 중간에서 자르지 않는다. 안쪽 프레임을 온전한 줄로 남기고 생략한 프레임 수를 적은 뒤
// 가장 바깥(진입) 프레임을 붙여, 구조화 스택을 읽지 않는 로그에서도 호출의 양 끝이 보이게 한다.
// 스냅샷이 이미 가운데를 뺀 경우(stackTruncated)에는 그 간격 자리에 수 없는 표시를 넣고, 간격을 넘어 프레임을
// 이어 붙이지 않는다. 남는 자리에는 진입 프레임 쪽부터 연속한 바깥 프레임을 더 넣는다. 간격은 앞쪽
// NeoScript::DiagnosticStackFramesPerEnd 개 바로 뒤에 있다고 본다.
// 오류가 난 가장 안쪽 프레임이 들어가면 다른 줄보다 먼저 확보한다. 남는 공간에서 실제 생략 수의 표시와
// 진입 프레임을 보존하고, 표시가 들어갈 수 없으면 온전한 안쪽 프레임에서 끝난다.
// lineCost 는 줄마다 더 드는 바이트다. 텍스트 모드 출력이 LF 마다 CR 을 붙일 때 1을 준다.
std::size_t AppendCallStack(char* buffer, std::size_t capacity, std::size_t used, const Error& error, std::size_t lineCost = 0);

// 편집 중인 문서의 열거형과 직접 가져온 공개 선언을 해당 문서의 별칭으로 기록한다.
struct ModuleEnumHints
{
    std::string sourceName;
    std::map<std::string, std::vector<std::string>> members;
    std::map<std::string, std::string> functionResults;
    // 편집기가 요청한 경우에만 공개 함수의 모듈 이름과 선언 위치를 기록한다.
    bool collectFunctionLocations = false;
    std::map<std::string, std::pair<std::string, std::size_t>> functionLocations;
    // 정의 이동용 위치는 병합·이름 치환 전 원본의 이름 토큰을 가리킨다. 파일 이름은 선언마다 복사하지 않는다.
    bool collectDefinitions = false;
    std::map<std::string, std::pair<ModuleSourceName, std::size_t>> definitions;
    std::map<std::string, std::vector<std::string>> functionParameters;
    std::map<std::string, std::map<std::string, std::string>> structures;
    std::map<std::string, std::string> globals;
    // 직접 가져온 여러 별칭은 첫 별칭의 타입을 공유한다. 간접 타입의 키는 현재 묶음에서만 유효하고
    // 사용자가 입력하는 모듈 이름이나 자동완성 후보로 쓰지 않는다. 필드 표가 없으면 열거형이다.
    std::map<std::string, std::string> typeAliases, indirectNames;
    std::map<std::string, std::map<std::string, std::string>> indirectStructures;
    void Clear()
    {
        members.clear(); functionResults.clear(); functionParameters.clear(); functionLocations.clear(); definitions.clear();
        structures.clear(); globals.clear(); typeAliases.clear(); indirectNames.clear(); indirectStructures.clear();
    }
};

// 합친 결과도 반드시 정적 프런트엔드를 통과해야 한다. 동적 백엔드 소스는 생성하지 않는다.
// externalNames에는 모듈에서 사용할 호스트 타입·전역 이름을 명시한다.
// implementation은 별칭을 추가하지 않고 진입 파일보다 먼저 초기화한다.
// checkOnly는 검사 대상이 구현 모듈의 의존 파일이면 그 모듈로 검사한다. 실행 시에는 항상 진입 파일이다.
// privateEntrySource는 콘솔 내부 진입점만 전달한다. 일반 임베딩 컴파일은 항상 nullptr을 사용한다.
bool BundleModules(const std::string& source, const std::string& sourceName,
    const ModuleLoader& loader, ModuleBundle& result, Error& error,
    const std::vector<std::string>& externalNames = std::vector<std::string>(),
    const std::vector<CompileDefine>* defines = nullptr, std::size_t diagnosticLimit = 100,
    const std::string* privateEntrySource = nullptr, const ModuleCacheKey& cacheKey = ModuleCacheKey(),
    ModuleEnumHints* enumHints = nullptr, const StaticDefineTable* symbols = nullptr,
    const ModuleSource* implementation = nullptr, bool checkOnly = false);

}
