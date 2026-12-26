#ifndef NEOCORE_C_H
#define NEOCORE_C_H

#include <stdint.h>

#if defined(NEOCORE_C_STATIC)
# define NC_API
#elif defined(_WIN32)
# if defined(NEOCORE_C_BUILD)
#  define NC_API __declspec(dllexport)
# else
#  define NC_API __declspec(dllimport)
# endif
#else
# define NC_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NcProgram NcProgram;
typedef struct NcInstance NcInstance;
typedef struct NcArguments NcArguments;
typedef struct NcResult NcResult;
typedef struct NcValue NcValue;
typedef struct NcBytes NcBytes;
typedef struct NcOptions NcOptions;
typedef struct NcHostCall NcHostCall;
typedef struct NcModuleOutput NcModuleOutput;
typedef struct NcHttpRequest NcHttpRequest;
typedef struct NcHttpResponse NcHttpResponse;

typedef void (*NcRelease)(void* userData);
// 프로세스 공용 콜백은 여러 작업 스레드에서 동시에 실행될 수 있다.
// 콜백이 끝나기 전에 필요한 텍스트를 복사하고 작업 중에는 등록을 변경하지 않는다.
typedef void (*NcLogCallback)(void* userData, int32_t error, const char* text, uint32_t length);
NC_API int32_t NcSetLogHandler(NcLogCallback callback, void* userData, NcRelease release);
typedef struct NcField { const char* name; uint32_t length; uint32_t type; } NcField;
typedef void* (*NcObjectResolver)(void* userData, uint32_t type, uint64_t object);
typedef int32_t (*NcHostCallback)(void* userData, NcHostCall* call);
typedef int32_t (*NcModuleLoader)(void* userData, const char* module, uint32_t moduleLength,
    const char* importer, uint32_t importerLength, NcModuleOutput* output);
typedef void (*NcHttpTransport)(void* userData, const NcHttpRequest* request, NcHttpResponse* response);

enum NcStatus { NC_COMPLETED = 0, NC_SUSPENDED = 1, NC_FAILED = 2 };
enum NcDefineKind { NC_DEFINE_IDENTIFIER=0, NC_DEFINE_INT=1, NC_DEFINE_FLOAT=2, NC_DEFINE_STRING=3, NC_DEFINE_BOOL=4, NC_DEFINE_NULL=5 };
#define NEOCORE_C_ABI_VERSION 10
NC_API uint32_t NcGetAbiVersion(void);
enum NcKind { NC_VOID = 0, NC_INT = 1, NC_FLOAT = 2, NC_BOOL = 3, NC_STRING = 4, NC_NULL = 5,
    NC_VECTOR2 = 6, NC_VECTOR3 = 7, NC_VECTOR4 = 8, NC_QUATERNION = 9, NC_OBJECT = 10,
    NC_LIST = 11, NC_MAP = 12, NC_SET = 13, NC_ARRAY = 14, NC_FUNCTION = 15, NC_STRUCT = 16, NC_ARRAY32 = 17 };

NC_API NcProgram* NcCompile(const char* source, uint32_t sourceLength,
    const char* sourceName, uint32_t nameLength, int32_t debug, NcResult** result);
NC_API NcProgram* NcCompileWithOptions(const char* source, uint32_t sourceLength,
    const char* sourceName, uint32_t nameLength, int32_t debug, const NcOptions* options, NcResult** result);
NC_API void NcProgramDestroy(NcProgram* program);
// VM 단위 설정이다. 지연 파괴는 기본적으로 꺼져 있으며 해제량은 자동으로 조절한다.
NC_API void NcProgramSetDeferredDestruction(NcProgram* program, int32_t enabled);
NC_API int32_t NcProgramHasPendingCollection(NcProgram* program);
// 프레임마다 force=0으로 한 번 호출한다. 객체를 정리한 뒤 빈 풀 페이지를 반환한다.
// force=1은 두 단계의 예산과 보유 시간을 무시한다. 유휴 상태도 성공(1)이며
// 잘못된 핸들(null)이나 예외는 0이다. 잔여 객체 작업은 NcProgramHasPendingCollection으로 확인한다.
NC_API int32_t NcProgramCollectGarbage(NcProgram* program, int32_t force);
// 여유 시간이 알려진 프레임에서는 일반 수집 대신 호출한다. 0이면 추가 작업만 생략한다.
NC_API int32_t NcProgramCollectGarbageForFrame(NcProgram* program, uint32_t availableMicros);
NC_API int64_t NcAllocationStat(int32_t index);
NC_API void NcProgramSetEmptyPageHoldSeconds(NcProgram* program, float seconds);
NC_API void NcProgramSetTrimPagesPerCall(NcProgram* program, int32_t pages);
NC_API NcInstance* NcInstanceCreate(NcProgram* program, NcResult** result);
NC_API void NcInstanceDestroy(NcInstance* instance);
NC_API int32_t NcInstanceTryDestroy(NcInstance* instance);
// NcInstanceCreate와 NcReset은 전역 변수 초기화를 끝내고 반환한다. 아래 함수는 전역 코드만 시작한다.
NC_API NcResult* NcRun(NcInstance* instance);
// timeoutMs는 -1, instructionBudget은 0이면 각각 무제한이다. NC_SUSPENDED이면 NcResumeBudget으로 재개한다.
NC_API NcResult* NcRunLimited(NcInstance* instance, int32_t timeoutMs, uint32_t instructionBudget);
NC_API NcResult* NcCall(NcInstance* instance, const char* name, uint32_t nameLength,
    const NcArguments* arguments);
NC_API NcResult* NcResume(NcInstance* instance, double deltaTime);
// 첫 호출이 자동 실행하는 전역 코드는 제한하지 않는다. 전역 코드도 제한하려면 먼저 NcRunLimited를 완료한다.
NC_API NcResult* NcCallLimited(NcInstance* instance, const char* name, uint32_t nameLength,
    const NcArguments* arguments, int32_t timeoutMs, uint32_t instructionBudget);
NC_API NcResult* NcResumeBudget(NcInstance* instance, double deltaTime, uint32_t instructionBudget);
NC_API NcResult* NcCancel(NcInstance* instance);
NC_API NcResult* NcReset(NcInstance* instance);
NC_API int32_t NcIsSuspended(const NcInstance* instance);
NC_API int32_t NcIsRunning(const NcInstance* instance);
NC_API uint64_t NcInstanceId(const NcInstance* instance);
NC_API NcResult* NcInstanceSetHostObject(NcInstance* instance, const char* name, uint32_t length, uint64_t id);

NC_API NcArguments* NcArgumentsCreate(void);
NC_API void NcArgumentsDestroy(NcArguments* arguments);
NC_API int32_t NcArgumentsInt(NcArguments* arguments, int64_t value);
NC_API int32_t NcArgumentsFloat(NcArguments* arguments, double value);
NC_API int32_t NcArgumentsBool(NcArguments* arguments, int32_t value);
NC_API int32_t NcArgumentsString(NcArguments* arguments, const char* value, uint32_t length);
NC_API int32_t NcArgumentsNull(NcArguments* arguments);
NC_API int32_t NcArgumentsVector(NcArguments* arguments, int32_t kind, const float* components);
NC_API int32_t NcArgumentsObject(NcArguments* arguments, const char* typeName, uint32_t length, uint64_t id);
NC_API int32_t NcArgumentsValue(NcArguments* arguments, const NcValue* value);

NC_API void NcResultDestroy(NcResult* result);
NC_API int32_t NcResultStatus(const NcResult* result);
NC_API int32_t NcResultKind(const NcResult* result);
NC_API int64_t NcResultInt(const NcResult* result);
NC_API double NcResultFloat(const NcResult* result);
NC_API int32_t NcResultBool(const NcResult* result);
NC_API int32_t NcResultVector(const NcResult* result, float* components, uint32_t capacity);
NC_API uint64_t NcResultObject(const NcResult* result);
NC_API const char* NcResultObjectType(const NcResult* result, uint32_t* length);
NC_API const char* NcResultString(const NcResult* result, uint32_t* length);
NC_API const char* NcResultError(const NcResult* result, uint32_t* length);
NC_API const char* NcResultSource(const NcResult* result, uint32_t* length);
NC_API int32_t NcResultLine(const NcResult* result);
NC_API int32_t NcResultColumn(const NcResult* result);
NC_API NcValue* NcResultValue(const NcResult* result);
NC_API NcValue* NcArgumentsValueAt(const NcArguments* arguments, uint32_t index);
NC_API void NcValueDestroy(NcValue* value);
NC_API NcValue* NcValueClone(const NcValue* value);
NC_API NcValue* NcValueRetain(const NcValue* value);
NC_API int32_t NcValueKind(const NcValue* value);
NC_API const char* NcValueType(const NcValue* value, uint32_t* length);
NC_API int64_t NcValueInt(const NcValue* value);
NC_API double NcValueFloat(const NcValue* value);
NC_API int32_t NcValueBool(const NcValue* value);
NC_API const char* NcValueString(const NcValue* value, uint32_t* length);
NC_API int32_t NcValueVector(const NcValue* value, float* components, uint32_t capacity);
NC_API uint64_t NcValueObject(const NcValue* value);
NC_API uint64_t NcValueCount(const NcValue* value);
NC_API int32_t NcValueSameStorage(const NcValue* first, const NcValue* second);
NC_API NcResult* NcValueCreate(NcProgram* program, const char* typeName, uint32_t length);
NC_API NcResult* NcValueCreateFields(NcProgram* program, const char* typeName, uint32_t length, const NcArguments* fields);
NC_API NcResult* NcFindFunction(NcProgram* program, const char* name, uint32_t length);
NC_API NcResult* NcParseJson(NcProgram* program, const char* typeName, uint32_t typeLength, const char* json, uint32_t jsonLength, int32_t strictIntegers);
NC_API NcResult* NcToJson(NcProgram* program, const NcValue* value, int32_t sortKeys);
NC_API NcResult* NcValueAt(const NcValue* value, uint64_t index);
NC_API NcResult* NcValueKeyAt(const NcValue* value, uint64_t index);
NC_API NcResult* NcValueGet(const NcValue* value, const NcValue* key);
NC_API NcResult* NcValueContains(const NcValue* value, const NcValue* key);
NC_API NcResult* NcValueSet(const NcValue* value, uint64_t index, const NcValue* element);
NC_API NcResult* NcValuePut(const NcValue* value, const NcValue* key, const NcValue* element);
NC_API NcResult* NcValueAppend(const NcValue* value, const NcValue* element);
NC_API NcResult* NcValueRemove(const NcValue* value, const NcValue* key);
NC_API NcResult* NcValueResize(const NcValue* value, uint64_t count);
NC_API NcResult* NcValueReserve(const NcValue* value, uint64_t count);
NC_API NcResult* NcValueRemoveAt(const NcValue* value, uint64_t index);
NC_API NcResult* NcArrayReadInt64(const NcValue* value, uint64_t offset, int64_t* output, uint64_t count);
NC_API NcResult* NcArrayReadFloat64(const NcValue* value, uint64_t offset, double* output, uint64_t count);
NC_API NcResult* NcArrayReadInt32(const NcValue* value, uint64_t offset, int32_t* output, uint64_t count);
NC_API NcResult* NcArrayReadFloat32(const NcValue* value, uint64_t offset, float* output, uint64_t count);
NC_API NcResult* NcArrayWriteInt64(const NcValue* value, uint64_t offset, const int64_t* input, uint64_t count);
NC_API NcResult* NcArrayWriteFloat64(const NcValue* value, uint64_t offset, const double* input, uint64_t count);
NC_API NcResult* NcArrayWriteInt32(const NcValue* value, uint64_t offset, const int32_t* input, uint64_t count);
NC_API NcResult* NcArrayWriteFloat32(const NcValue* value, uint64_t offset, const float* input, uint64_t count);
NC_API NcResult* NcValueClear(const NcValue* value);
NC_API NcResult* NcCallFunction(NcInstance* instance, const NcValue* function, const NcArguments* arguments,
    int32_t timeoutMs, uint32_t instructionBudget);
NC_API NcResult* NcReadGlobal(NcInstance* instance, const char* name, uint32_t length);
NC_API NcResult* NcWriteGlobal(NcInstance* instance, const char* name, uint32_t length, const NcValue* value);
NC_API NcBytes* NcCompileImage(const char* source, uint32_t sourceLength,
    const char* sourceName, uint32_t nameLength, int32_t debug, const NcOptions* options, NcResult** result);
NC_API NcProgram* NcLoadImage(const uint8_t* bytes, uint64_t length, const NcOptions* options, NcResult** result);
NC_API void NcBytesDestroy(NcBytes* bytes);
NC_API const uint8_t* NcBytesData(const NcBytes* bytes, uint64_t* length);

NC_API NcOptions* NcOptionsCreate(void);
NC_API void NcOptionsDestroy(NcOptions* options);
// 등록한 타입, 선언과 컴파일 상수를 UTF-8 경로에 저장한다. 실패 시 0을 반환하며 NcOptionsError로 원인을 읽는다.
NC_API int32_t NcOptionsExportSchema(NcOptions* options, const char* path, uint32_t pathLength);
NC_API int32_t NcOptionsDefine(NcOptions* options, const char* name, uint32_t nameLength, int32_t kind, const char* text, uint32_t textLength);
NC_API int32_t NcOptionsSetResolver(NcOptions* options, NcObjectResolver resolver, void* userData, NcRelease release);
NC_API int32_t NcOptionsSetModuleLoader(NcOptions* options, NcModuleLoader loader, void* userData, NcRelease release);
NC_API int32_t NcOptionsSetHttpTransport(NcOptions* options, NcHttpTransport transport, void* userData, NcRelease release);
NC_API uint32_t NcTypeBuiltin(int32_t kind);
NC_API uint32_t NcTypeNullable(NcOptions* options, uint32_t element);
NC_API uint32_t NcTypeCollection(NcOptions* options, int32_t kind, uint32_t element, uint32_t key, uint32_t value);
NC_API uint32_t NcTypeFunction(NcOptions* options, uint32_t resultType, const uint32_t* parameters, uint32_t count);
NC_API uint32_t NcSchemaObject(NcOptions* options, const char* name, uint32_t length);
NC_API uint32_t NcSchemaStruct(NcOptions* options, const char* name, uint32_t length);
NC_API int32_t NcSchemaStructFields(NcOptions* options, uint32_t type, const NcField* fields, uint32_t count);
NC_API uint32_t NcSchemaMethod(NcOptions* options, uint32_t owner, const char* name, uint32_t length,
    uint32_t resultType, const uint32_t* parameters, uint32_t count,
    NcHostCallback callback, void* userData, NcRelease release);
/* Registers a method whose parameters may be outputs. modes holds one NcParameterMode per parameter;
   NULL means every parameter is an input. An out parameter is written with NcHostOut* and assigned
   back to the script variable after a successful call; an unwritten one leaves the variable unchanged. */
enum NcParameterMode { NC_PARAMETER_IN = 0, NC_PARAMETER_OUT = 1 };
NC_API uint32_t NcSchemaMethodOut(NcOptions* options, uint32_t owner, const char* name, uint32_t length,
    uint32_t resultType, const uint32_t* parameters, const uint8_t* modes, uint32_t count,
    NcHostCallback callback, void* userData, NcRelease release);
/* 마지막 N개 인자의 상수 식을 복사·검증한다. 생략된 인자는 컴파일러가 채운다. */
NC_API int32_t NcSchemaMethodDefaults(NcOptions* options, uint32_t owner, const char* name, uint32_t length,
    const char* const* expressions, const uint32_t* lengths, uint32_t count);
NC_API uint32_t NcSchemaEvent(NcOptions* options, uint32_t owner, const char* eventName, uint32_t eventLength,
    uint32_t callbackType, const char* registrationMethod, uint32_t methodLength,
    NcHostCallback callback, void* userData, NcRelease release);
NC_API int32_t NcSchemaProperty(NcOptions* options, uint32_t owner, const char* name, uint32_t length,
    uint32_t type, NcHostCallback getter, NcHostCallback setter, void* userData, NcRelease release);
NC_API int32_t NcSchemaGlobal(NcOptions* options, const char* name, uint32_t length, uint32_t type, uint64_t id);
NC_API const char* NcOptionsError(const NcOptions* options, uint32_t* length);
NC_API uint32_t NcHostArgumentCount(const NcHostCall* call);
NC_API int32_t NcHostIsNull(const NcHostCall* call, uint32_t index);
NC_API NcValue* NcHostArgument(NcHostCall* call, uint32_t index);
NC_API void NcHostReturnValue(NcHostCall* call, const NcValue* value);
NC_API NcResult* NcHostCallFunction(NcHostCall* call, const NcValue* function, const NcArguments* arguments);
NC_API int64_t NcHostInt(NcHostCall* call, uint32_t index);
NC_API double NcHostFloat(NcHostCall* call, uint32_t index);
NC_API int32_t NcHostBool(NcHostCall* call, uint32_t index);
NC_API const char* NcHostString(NcHostCall* call, uint32_t index, uint32_t* length);
NC_API int32_t NcHostVector(NcHostCall* call, uint32_t index, float* output, uint32_t capacity);
NC_API uint64_t NcHostObject(NcHostCall* call, uint32_t index);
NC_API uint64_t NcHostReceiverId(const NcHostCall* call);
NC_API uint64_t NcHostCallerInstanceId(const NcHostCall* call);
NC_API void* NcHostResolveReceiver(NcHostCall* call);
NC_API void* NcHostResolveObject(NcHostCall* call, uint32_t index);
NC_API void NcHostReturnInt(NcHostCall* call, int64_t value);
NC_API void NcHostReturnFloat(NcHostCall* call, double value);
NC_API void NcHostReturnBool(NcHostCall* call, int32_t value);
NC_API void NcHostReturnString(NcHostCall* call, const char* value, uint32_t length);
NC_API int32_t NcHostReturnJson(NcHostCall* call, const char* json, uint32_t length, int32_t strictIntegers);
NC_API void NcHostReturnVector(NcHostCall* call, int32_t kind, const float* components);
NC_API void NcHostReturnObject(NcHostCall* call, uint64_t id);
NC_API void NcHostReturnNull(NcHostCall* call);
/* Out parameter writers. index is the parameter index; writing a parameter that is not declared out,
   or a value of another type, fails the call. */
NC_API int32_t NcHostIsOut(const NcHostCall* call, uint32_t index);
NC_API void NcHostOutValue(NcHostCall* call, uint32_t index, const NcValue* value);
NC_API void NcHostOutInt(NcHostCall* call, uint32_t index, int64_t value);
NC_API void NcHostOutFloat(NcHostCall* call, uint32_t index, double value);
NC_API void NcHostOutBool(NcHostCall* call, uint32_t index, int32_t value);
NC_API void NcHostOutString(NcHostCall* call, uint32_t index, const char* value, uint32_t length);
NC_API void NcHostOutVector(NcHostCall* call, uint32_t index, int32_t kind, const float* components);
NC_API void NcHostOutObject(NcHostCall* call, uint32_t index, uint64_t id);
NC_API void NcHostOutNull(NcHostCall* call, uint32_t index);
NC_API void NcHostFail(NcHostCall* call, const char* error, uint32_t length);
NC_API NcResult* NcHostCallScript(NcHostCall* call, const char* name, uint32_t length, const NcArguments* arguments);
NC_API void NcModuleSource(NcModuleOutput* output, const char* source, uint32_t length, const char* name, uint32_t nameLength);
NC_API void NcModuleError(NcModuleOutput* output, const char* error, uint32_t length);
NC_API const char* NcHttpMethod(const NcHttpRequest* request, uint32_t* length);
NC_API const char* NcHttpUrl(const NcHttpRequest* request, uint32_t* length);
NC_API const char* NcHttpBody(const NcHttpRequest* request, uint32_t* length);
NC_API uint32_t NcHttpHeaderCount(const NcHttpRequest* request);
NC_API const char* NcHttpHeaderName(const NcHttpRequest* request, uint32_t index, uint32_t* length);
NC_API const char* NcHttpHeaderValue(const NcHttpRequest* request, uint32_t index, uint32_t* length);
// 큐 대기 시간을 뺀 전송 제한 시간(밀리초). -1은 무제한이다.
NC_API int32_t NcHttpTimeout(const NcHttpRequest* request);
NC_API int32_t NcHttpIsCancelled(const NcHttpRequest* request);
// success는 전송 결과다. HTTP 응답 코드를 알면 WithStatus를 쓰고, 알 수 없으면 0을 전달한다.
NC_API void NcHttpCompleteWithStatus(NcHttpResponse* response, int32_t success, int32_t statusCode,
    const char* body, uint32_t length, const char* error, uint32_t errorLength);
NC_API void NcHttpComplete(NcHttpResponse* response, int32_t success, const char* body, uint32_t length,
    const char* error, uint32_t errorLength);

#ifdef __cplusplus
}
#endif
#endif
