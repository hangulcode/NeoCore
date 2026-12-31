#include "NeoSljit.h"

#ifdef NEOCORE_WIN64_UNWIND
#include <string.h>

// x64 UNWIND_INFO v1. 프롤로그에는 길이가 바뀌는 점프가 없어 현재 크기가 명령 끝 오프셋이다.
enum { NeoPushNonvol = 0, NeoAllocLarge = 1, NeoAllocSmall = 2, NeoSaveXmm128 = 8 };

static sljit_s32 neo_unwind_begin(struct sljit_compiler* compiler)
{
    struct NeoWin64Unwind* info;
    // 코드 버퍼 하나에 진입점 하나만 허용한다.
    if (compiler->size || compiler->user_data)
        return compiler->error = SLJIT_ERR_UNSUPPORTED;
    info = (struct NeoWin64Unwind*)sljit_alloc_memory(compiler, sizeof(*info));
    if (!info) return compiler->error = SLJIT_ERR_ALLOC_FAILED;
    memset(info, 0, sizeof(*info));
    info->version = 1;
    sljit_compiler_set_user_data(compiler, info);
    return SLJIT_SUCCESS;
}

// Windows는 복구 명령을 역순으로 읽는다. 추가 슬롯은 해당 명령 바로 뒤에 둔다.
static sljit_s32 neo_unwind_op(struct sljit_compiler* compiler, int op, int reg, int extra)
{
    struct NeoWin64Unwind* info = (struct NeoWin64Unwind*)compiler->user_data;
    const int slots = extra < 0 ? 1 : 2;
    if (compiler->size > 255 || info->count + slots > 32 || extra > 65535)
        return compiler->error = SLJIT_ERR_UNSUPPORTED;
    memmove(info->codes + slots, info->codes, info->count * sizeof(sljit_u16));
    info->codes[0] = (sljit_u16)(compiler->size | (op << 8) | (reg << 12));
    if (slots == 2) info->codes[1] = (sljit_u16)extra;
    info->count = (sljit_u8)(info->count + slots);
    return SLJIT_SUCCESS;
}

static sljit_s32 neo_unwind_alloc(struct sljit_compiler* compiler, sljit_s32 bytes)
{
    if (!bytes) return SLJIT_SUCCESS;
    if (bytes <= 128) return neo_unwind_op(compiler, NeoAllocSmall, bytes / 8 - 1, -1);
    return neo_unwind_op(compiler, NeoAllocLarge, 0, bytes / 8);
}

static sljit_s32 neo_unwind_end(struct sljit_compiler* compiler)
{
    struct NeoWin64Unwind* info = (struct NeoWin64Unwind*)compiler->user_data;
    if (compiler->size > 255) return compiler->error = SLJIT_ERR_UNSUPPORTED;
    info->prolog = (sljit_u8)compiler->size;
    return SLJIT_SUCCESS;
}
#endif

#include "../../ThirdParty/sljit/sljit_src/sljitLir.c"
