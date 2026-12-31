#pragma once

// SLJIT 자체의 실행 메모리 할당을 막고 코드 캐시가 지정한 버퍼만 사용한다.
#define SLJIT_EXECUTABLE_ALLOCATOR 0
#define SLJIT_MALLOC_EXEC(size, data) NULL
#define SLJIT_FREE_EXEC(ptr, data) ((void)0)
#define SLJIT_ARGUMENT_CHECKS 1
#define SLJIT_DEBUG 0
#define SLJIT_VERBOSE 0
#include "../../ThirdParty/sljit/sljit_src/sljitLir.h"

#if !defined(SLJIT_CONFIG_X86_64) && !defined(SLJIT_CONFIG_ARM_64)
#error NeoCore JIT requires x86-64 or AArch64
#endif
