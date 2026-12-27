#pragma once

#include "NeoCoreHostSchema.h"
#include "NeoCoreOptions.h"
#include <functional>
#include <map>
#include <unordered_map>

namespace NeoCore
{
// 콘솔의 구현 모듈만 접근하는 등록 API와 타입별 ID 검사 바인딩이다. 일반 엔진 호스트에는 적용하지 않는다.
struct ScriptHostCompileConfig
{
    // 원래 진입 파일 앞에서 한 번 초기화할 콘솔 전용 모듈이다.
    ModuleSource implementation;
    std::string apiGlobal;
    TypeId apiType = InvalidType;
    // 멤버별 서명은 스키마 확장 전에 한 번 만든다. 별칭은 경로를 따라 같은 ID를 찾는다.
    void PrepareMembers(HostSchema& schema);
    HostBindingId Resolve(const HostSchema& schema, const std::string& path) const;
    TypeId CallbackType(HostBindingId id) const
    {
        return id && id <= callbacks.size() ? callbacks[id - 1] : InvalidType;
    }
    std::map<TypeId, HostBindingId> validators;
    std::function<bool(const std::string&)> allowsSource;
private:
    std::unordered_map<std::string, HostBindingId> members;
    std::vector<TypeId> callbacks;
};

std::string HostMemberPath(const HostSchema& schema, const HostBinding& binding);
}
