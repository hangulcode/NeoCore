#pragma once

#include <new>
#include <utility>

namespace NeoCoreInternal
{
// 함수 안의 static으로만 쓴다. 전역 호스트가 main 이후에도 읽는 고정 표를
// 첫 사용 때 한 번 만들고 종료 콜백에 등록하지 않는다. 호스트가 먼저 생성된 경우
// 표가 먼저 파괴되는 문제와, 종료 중인 작업 스레드가 atexit 잠금을 기다리는 문제를 막는다.
// 테이블 내부의 메모리도 끝까지 남으므로 런타임, 스레드, 사용자 데이터는 담지 않는다.
template<class T> class ProcessStorage
{
public:
    template<class... Args>
    explicit ProcessStorage(Args&&... args)
        : value_(::new (static_cast<void*>(storage_)) T(std::forward<Args>(args)...)) {}

    ProcessStorage(const ProcessStorage&) = delete;
    ProcessStorage& operator=(const ProcessStorage&) = delete;
    const T& Get() const { return *value_; }
    T& Get() { return *value_; }

private:
    alignas(T) unsigned char storage_[sizeof(T)];
    T* const value_;
};

// 기본 생성되는 읽기 전용 값은 타입마다 하나만 공유한다.
template<class T> const T& ProcessConstant()
{
    static const ProcessStorage<T> value;
    return value.Get();
}
}
