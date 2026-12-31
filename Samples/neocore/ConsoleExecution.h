#pragma once

#include "NeoCore.h"

// 일반 파일은 sleep 횟수나 플랫폼의 타이머 해상도에 관계없이 끝까지 실행한다.
// 자동 검사와 개별 샘플 실행만 무한 대기를 막기 위해 재개 횟수를 제한한다.
template<class Wait>
NeoCore::Result RunConsoleProgram(NeoCore::Program& program, bool sample, Wait wait, bool enableJit = false)
{
    unsigned remaining = 30000;
    NeoCore::ExecutionLimits options;
    options.enableJit = enableJit;
    NeoCore::Result result = program.Run(options);
    while (result.ok() && result.suspended())
    {
        if (sample)
        {
            if (remaining == 0) break;
            --remaining;
        }
        wait();
        result = program.Resume(0.0, 0, enableJit);
    }
    return result;
}
