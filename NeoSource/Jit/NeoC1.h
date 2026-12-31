#pragma once

namespace NeoScript { class CNeoVMProgram; struct VarInfo; }

namespace NeoCore {
struct JitStats;
namespace Jit {

class C1State;
void Destroy(C1State* state);

// -1이면 아직 어떤 명령도 실행하지 않았다. 그 외에는 VM이 이어서 처리할 명령 위치다.
int Execute(NeoScript::CNeoVMProgram& program, int id, int pc, NeoScript::VarInfo* frame, NeoScript::VarInfo* globals);
JitStats ReadStats(const NeoScript::CNeoVMProgram& program);

} // namespace Jit
} // namespace NeoCore
