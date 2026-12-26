#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace NeoScript
{
// RFC 9110의 필드 이름은 비어 있지 않은 ASCII 토큰이다. 로케일에 따라 문자를 추가하지 않는다.
inline bool IsValidHttpHeaderName(const std::string& name)
{
    return !name.empty() && name.find_first_not_of(
        "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz!#$%&'*+-.^_`|~") == std::string::npos;
}

// 값에는 수평 탭만 제어 문자로 허용한다. 중간 NUL까지 검사하고 UTF-8 바이트는 보존한다.
inline bool IsValidHttpHeaderValue(const std::string& value)
{
    for (unsigned char c : value)
        if ((c < 0x20 && c != '\t') || c == 0x7f) return false;
    return true;
}

// 요청 문자열은 작업 스레드 호출 동안 유효하다. Send가 끝나면 보관하지 않는다.
struct HttpRequest
{
    std::string method;
    std::string url;
    std::string body;
    // 스크립트에서 추가한 헤더는 위 두 검사를 통과했다. 전송기별 제약은 별도로 확인한다.
    std::vector<std::pair<std::string, std::string> > headers;
    // 제출부터 송신 직전까지 쓴 시간을 뺀 잔여 밀리초다. 양수인 잔여 시간은 올림한다.
    // -1은 무제한이다. 큐에서 만료된 요청은 Send에 오지 않는다. 종료 취소는 별도로 확인한다.
    int timeoutMs = 30000;
    std::shared_ptr<const std::atomic<bool> > cancellation;
    bool IsCancelled() const { return cancellation && cancellation->load(); }
};

struct HttpResponse
{
    // HTTP 상태 코드와 별개로 전송의 완료 여부를 나타낸다.
    bool success = false;
    std::string body;
    std::string error;
    // 응답에서 받은 HTTP 상태 코드다. 호스트가 코드를 얻지 못했거나 제공하지 않으면 0이다.
    int statusCode = 0;
};

class IHttpTransport
{
public:
    virtual ~IHttpTransport() {}
    // VM을 재진입하지 않는다. 여러 런타임이 공유하면 동시 호출에 대응해야 한다.
    // 대기 중에도 IsCancelled()를 주기적으로 확인하고 취소되면 신속히 반환한다.
    virtual HttpResponse Send(const HttpRequest& request) = 0;
};
}
