#pragma once

#include "NeoVMMap.h"

namespace NeoScript
{
// 호출 경계와 VM 슬롯은 같은 성분 순서를 사용한다. 쿼터니언은 w, x, y, z 순서다.
inline float BoundaryValue::VectorComponent(int index) const
{
    assert(index >= 0 && index < VectorComponentCount());
    return index < 2 ? _vecXY[index] : _upper._vecXY[index - 2];
}

template<int Dimension> inline void BoundaryValue::CopyVectorComponents(float* out) const
{
    assert(VectorComponentCount() == Dimension);
    std::memmove(out, static_cast<const void*>(this), sizeof(float) * Dimension);
}

inline void BoundaryValue::CopyVectorComponents(float* out) const
{
    std::memmove(out, static_cast<const void*>(this), sizeof(float) * VectorComponentCount());
}

inline float ValueRef::VectorComponent(int index) const
{
    assert(index >= 0 && index < VectorComponentCount());
    return value_[index / 2]._vecXY[index % 2];
}

inline void ValueRef::CopyVectorComponents(float* out) const
{
    std::memmove(out, static_cast<const void*>(value_), sizeof(float) * VectorComponentCount());
}

template<int Dimension> inline void ValueRef::CopyVectorComponents(float* out) const
{
    assert(VectorComponentCount() == Dimension);
    std::memmove(out, static_cast<const void*>(value_), sizeof(float) * Dimension);
}

} // namespace NeoScript
