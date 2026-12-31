// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/executor.h"
#include "gc/controller.h"
#include "runtime/escape.h"
#include "runtime/refslot.h"

#include <algorithm>
#include <cstring>
#include <new>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Executor {

namespace {

template <typename... T>
ErrCode logError(const ErrCode &Code, const AST::Instruction Instr,
                 T &&...F) noexcept {
  spdlog::error(Code);
  (F(), ...);
  spdlog::error(ErrInfo::InfoInstruction(Instr.getOpCode(), Instr.getOffset()));
  return Code;
}

ErrCode logError(const ErrCode &Code, const AST::Instruction Instr) noexcept {
  spdlog::error(Code);
  spdlog::error(ErrInfo::InfoInstruction(Instr.getOpCode(), Instr.getOffset()));
  return Code;
}

constexpr uint32_t kFieldBase = sizeof(Runtime::HeapHeader);

/// Checked address of `Bytes` bytes at the field position `Pos` of `View`.
Expect<uint8_t *> getFieldSpan(const Runtime::RefHeap::DataView &View,
                               uint64_t Pos, uint64_t Bytes) noexcept {
  if (auto *P = View.getSpan(kFieldBase + Pos, Bytes)) {
    return P;
  }
  return Unexpect(ErrCode::Value::MemoryOutOfBounds);
}

uint32_t arrayLength(const RefVariant &Ref) noexcept {
  auto *Heap = Runtime::RefHeap::getGlobal();
  const uint64_t Off = Heap != nullptr ? Ref.getOffset() : 0;
  const auto *Header = Off != 0 ? Heap->getHeader(Off) : nullptr;
  return Header != nullptr ? Header->Length : 0;
}

/// Allocator of the process-wide heap, which holds a struct or an array.
GC::Allocator &getAllocator() noexcept {
  return Runtime::RefHeap::getGlobal()->getController()->getAllocator();
}

uint64_t *getRefSlot(uint8_t *Field) noexcept {
  return reinterpret_cast<uint64_t *>(Field);
}

/// Whether the stores of one bulk operation of a running mutator need the
/// barrier. The operation reads the phase once, after its last safepoint.
bool isMarking(const GC::Allocator &Alloc) noexcept {
  return Alloc.getPhase().Current == GC::Phase::Marking;
}

RefVariant loadRef(const uint64_t *Slot) noexcept {
  RefVariant Ref;
  *Runtime::RefSlot::word(Ref) = Runtime::RefSlot::loadAcquire(Slot);
  return Ref;
}

// Fields hold the bytes of these values, which memcpy writes and reads.
static_assert(std::is_trivially_copyable_v<uint128_t>);

/// Write a field that holds no reference.
void writeNumber(uint8_t *Dst, const ValType &Type,
                 const ValVariant &Val) noexcept {
  auto Write = [Dst](auto V) noexcept { std::memcpy(Dst, &V, sizeof(V)); };
  switch (Type.getCode()) {
  case TypeCode::I8:
    return Write(static_cast<uint8_t>(Val.get<uint32_t>()));
  case TypeCode::I16:
    return Write(static_cast<uint16_t>(Val.get<uint32_t>()));
  case TypeCode::I32:
    return Write(Val.get<uint32_t>());
  case TypeCode::F32:
    return Write(Val.get<float>());
  case TypeCode::I64:
    return Write(Val.get<uint64_t>());
  case TypeCode::F64:
    return Write(Val.get<double>());
  case TypeCode::V128:
    return Write(Val.get<uint128_t>());
  default:
    assumingUnreachable();
  }
}

/// Run the escape check on a reference that goes into an object. An object has
/// no owner module.
void markStored(const RefVariant &Ref) noexcept {
  Runtime::markEscaped(Ref, nullptr);
}

/// Write a field of an object that other threads can read.
void writeField(uint8_t *Dst, const ValType &Type,
                const ValVariant &Val) noexcept {
  if (Type.isRefType()) {
    const auto Ref = Val.get<RefVariant>();
    markStored(Ref);
    getAllocator().storeRef(getRefSlot(Dst), Ref);
  } else {
    writeNumber(Dst, Type, Val);
  }
}

/// Write the first value of a reference field of an object that is not
/// published yet. The caller ran the escape check.
void initRef(uint8_t *Dst, const RefVariant &Ref) noexcept {
  new (Dst) uint64_t(Ref.getOffset());
}

/// Write the first value of a field of an object that is not published yet.
void initField(uint8_t *Dst, const ValType &Type,
               const ValVariant &Val) noexcept {
  if (Type.isRefType()) {
    const auto Ref = Val.get<RefVariant>();
    markStored(Ref);
    initRef(Dst, Ref);
  } else {
    writeNumber(Dst, Type, Val);
  }
}

/// Write `Val` to the `Count` fields of `Size` bytes at `Dst`, which hold no
/// references. The value is encoded once, then its bytes are copied.
void fillNumbers(uint8_t *Dst, const ValType &Type, const uint32_t Size,
                 const uint32_t Count, const ValVariant &Val) noexcept {
  if (Count == 0) {
    return;
  }
  writeNumber(Dst, Type, Val);
  const uint64_t Total = static_cast<uint64_t>(Count) * Size;
  for (uint64_t Done = Size; Done < Total;) {
    const uint64_t Bytes = std::min(Done, Total - Done);
    std::memcpy(Dst + Done, Dst, Bytes);
    Done += Bytes;
  }
}

ValVariant readField(const uint8_t *Src, const ValType &Type,
                     const bool IsSigned) noexcept {
  auto Read = [Src](auto V) noexcept {
    std::memcpy(&V, Src, sizeof(V));
    return V;
  };
  switch (Type.getCode()) {
  case TypeCode::I8: {
    const auto V = static_cast<uint32_t>(Read(uint8_t(0)));
    return makeCleanVal(IsSigned ? (V ^ 0x80U) - 0x80U : V);
  }
  case TypeCode::I16: {
    const auto V = static_cast<uint32_t>(Read(uint16_t(0)));
    return makeCleanVal(IsSigned ? (V ^ 0x8000U) - 0x8000U : V);
  }
  case TypeCode::I32:
    return makeCleanVal(Read(uint32_t(0)));
  case TypeCode::F32:
    return makeCleanVal(Read(0.0f));
  case TypeCode::I64:
    return makeCleanVal(Read(uint64_t(0)));
  case TypeCode::F64:
    return makeCleanVal(Read(0.0));
  case TypeCode::V128:
    return makeCleanVal(Read(static_cast<uint128_t>(0U)));
  default:
    return makeCleanVal(loadRef(reinterpret_cast<const uint64_t *>(Src)));
  }
}

/// Call `F` with the bytes of `Cnt` elements of `Size` bytes from `Start` in
/// the data segment while the segment is locked. Fails with MemoryOutOfBounds
/// if the segment is too short.
template <typename Fn>
Expect<void> readSegment(const Runtime::Instance::DataInstance &Data,
                         const uint32_t Start, const uint32_t Cnt,
                         const uint32_t Size, Fn &&F) noexcept {
  const bool Done = Data.withData([&](Span<const Byte> Bytes) noexcept {
    if (static_cast<uint64_t>(Start) + static_cast<uint64_t>(Cnt) * Size >
        Bytes.size()) {
      return false;
    }
    F(Bytes.data() + Start);
    return true;
  });
  if (!Done) {
    return Unexpect(ErrCode::Value::MemoryOutOfBounds);
  }
  return {};
}

/// Same for the references of `Cnt` elements in the element segment. Fails with
/// TableOutOfBounds.
template <typename Fn>
Expect<void> readSegment(const Runtime::Instance::ElementInstance &Elem,
                         const uint32_t Start, const uint32_t Cnt,
                         Fn &&F) noexcept {
  const bool Done = Elem.withRefs([&](Span<const RefVariant> Refs) noexcept {
    if (static_cast<uint64_t>(Start) + static_cast<uint64_t>(Cnt) >
        Refs.size()) {
      return false;
    }
    F(Refs.data() + Start);
    return true;
  });
  if (!Done) {
    return Unexpect(ErrCode::Value::TableOutOfBounds);
  }
  return {};
}

/// Copy `Cnt` little-endian elements of `Size` bytes from a data segment.
void copySegment(uint8_t *Dst, const uint8_t *Src, const uint32_t Cnt,
                 const uint32_t Size) noexcept {
  if constexpr (Endian::native == Endian::little) {
    if (Cnt != 0) {
      std::memcpy(Dst, Src, static_cast<size_t>(Cnt) * Size);
    }
  } else {
    auto Copy = [&](auto X) noexcept {
      for (uint32_t I = 0; I < Cnt; I++) {
        EndianValue<decltype(X)> V;
        std::memcpy(&V.raw(), Src + static_cast<size_t>(I) * Size, sizeof(X));
        X = V.le();
        std::memcpy(Dst + static_cast<size_t>(I) * Size, &X, sizeof(X));
      }
    };
    switch (Size) {
    case 1:
      return Copy(uint8_t(0));
    case 2:
      return Copy(uint16_t(0));
    case 4:
      return Copy(uint32_t(0));
    case 8:
      return Copy(uint64_t(0));
    default:
      return Copy(static_cast<uint128_t>(0U));
    }
  }
}

void logArrayOOB(const ErrCode &Code, const uint32_t Idx, const uint32_t Cnt,
                 const RefVariant &Ref) noexcept {
  if (Code == ErrCode::Value::ArrayOutOfBounds) {
    spdlog::error(ErrInfo::InfoBoundary(static_cast<uint64_t>(Idx), Cnt,
                                        arrayLength(Ref)));
  }
}

void logDoubleArrayOOB(const ErrCode &Code, const uint32_t Idx1,
                       const uint32_t Cnt1, const RefVariant &Ref1,
                       const uint32_t Idx2, const uint32_t Cnt2,
                       const RefVariant &Ref2) noexcept {
  if (Code == ErrCode::Value::ArrayOutOfBounds) {
    const uint32_t Len1 = arrayLength(Ref1);
    const uint32_t Len2 = arrayLength(Ref2);
    if (static_cast<uint64_t>(Idx1) + static_cast<uint64_t>(Cnt1) > Len1) {
      spdlog::error(
          ErrInfo::InfoBoundary(static_cast<uint64_t>(Idx1), Cnt1, Len1));
    } else if (static_cast<uint64_t>(Idx2) + static_cast<uint64_t>(Cnt2) >
               Len2) {
      spdlog::error(
          ErrInfo::InfoBoundary(static_cast<uint64_t>(Idx2), Cnt2, Len2));
    }
  }
}

void logMemoryOOB(const ErrCode &Code,
                  const Runtime::Instance::DataInstance &DataInst,
                  const uint32_t Idx, const uint32_t Length) noexcept {
  if (Code == ErrCode::Value::MemoryOutOfBounds) {
    const auto Size = DataInst.withData(
        [](Span<const Byte> Bytes) noexcept { return Bytes.size(); });
    spdlog::error(ErrInfo::InfoBoundary(static_cast<uint64_t>(Idx), Length,
                                        static_cast<uint32_t>(Size)));
  }
}

void logTableOOB(const ErrCode &Code,
                 const Runtime::Instance::ElementInstance &ElemInst,
                 const uint32_t Idx, const uint32_t Length) noexcept {
  if (Code == ErrCode::Value::TableOutOfBounds) {
    const auto Size = ElemInst.withRefs(
        [](Span<const RefVariant> Refs) noexcept { return Refs.size(); });
    spdlog::error(ErrInfo::InfoBoundary(static_cast<uint64_t>(Idx), Length,
                                        static_cast<uint32_t>(Size)));
  }
}

/// Reserve a struct or an array of the process-wide heap. The call can run a
/// cycle, so each reference input is in a root.
Expect<Runtime::RefHeap::DataReservation>
reserveObject(const Runtime::HeapKind Kind, const uint32_t TypeId,
              const uint32_t Length, const uint64_t Bytes) noexcept {
  EXPECTED_TRY(auto *Heap, Runtime::RefHeap::tryGetGlobal());
  return Heap->getController()->getAllocator().reserve(Kind, TypeId, Length,
                                                       Bytes);
}

Expect<Runtime::RefHeap::DataReservation>
reserveArray(const Runtime::Instance::ModuleInstance &ModInst,
             const uint32_t TypeIdx, const uint32_t Length,
             const uint32_t ElemSize) noexcept {
  return reserveObject(Runtime::HeapKind::Array,
                       ModInst.getCanonicalTypeId(TypeIdx), Length,
                       static_cast<uint64_t>(Length) * ElemSize);
}

} // namespace

Expect<void>
Executor::runRefNullOp(Runtime::StackManager &StackMgr) const noexcept {
  StackMgr.push(RefVariant());
  return {};
}

Expect<void>
Executor::runRefIsNullOp(Runtime::StackManager &StackMgr) const noexcept {
  const auto Val = StackMgr.peekTop<RefVariant>();
  StackMgr.emplaceTop<uint32_t>(Val.isNull() ? 1U : 0U);
  return {};
}

Expect<void> Executor::runRefFuncOp(Runtime::StackManager &StackMgr,
                                    uint32_t Idx) const noexcept {
  const auto *FuncInst = getFuncInstByIdx(StackMgr.getModule(), Idx);
  StackMgr.push(RefVariant::makeFunc(FuncInst->getHeapOffset()));
  return {};
}

Expect<void>
Executor::runRefEqOp(Runtime::StackManager &StackMgr) const noexcept {
  auto [Val2, Val1] = StackMgr.popsPeekTop<RefVariant, RefVariant>();
  StackMgr.emplaceTop<uint32_t>(Val1.isSameRef(Val2) ? 1U : 0U);
  return {};
}

Expect<void>
Executor::runRefAsNonNullOp(Runtime::StackManager &StackMgr,
                            const AST::Instruction Instr) const noexcept {
  if (StackMgr.peekTop<RefVariant>().isNull()) {
    return Unexpect(logError(ErrCode::Value::CastNullToNonNull, Instr));
  }
  return {};
}

Expect<void> Executor::runStructNewOp(Runtime::StackManager &StackMgr,
                                      const uint32_t TypeIdx,
                                      const AST::Instruction Instr,
                                      const bool IsDefault) const noexcept {
  StackMgr.getRegistration().getController().autoCollect();
  uint32_t N = 0;
  if (!IsDefault) {
    const auto &CompType = getCompositeTypeByIdx(StackMgr.getModule(), TypeIdx);
    N = static_cast<uint32_t>(CompType.getFieldTypes().size());
  }
  EXPECTED_TRY(auto Ref,
               structNew(StackMgr.getModule(), TypeIdx, StackMgr.getTopSpan(N))
                   .map_error([&](auto E) { return logError(E, Instr); }));
  StackMgr.dropTop(N);
  StackMgr.push(std::move(Ref));
  return {};
}

Expect<void> Executor::runStructGetOp(Runtime::StackManager &StackMgr,
                                      const uint32_t TypeIdx,
                                      const uint32_t Off,
                                      const AST::Instruction Instr,
                                      const bool IsSigned) const noexcept {
  const auto Ref = StackMgr.peekTop<RefVariant>();
  EXPECTED_TRY(auto Val,
               structGet(StackMgr.getModule(), Ref, TypeIdx, Off, IsSigned)
                   .map_error([&](auto E) { return logError(E, Instr); }));
  StackMgr.dropTop(1);
  StackMgr.pushTyped(
      Val, getStructStorageTypeByIdx(StackMgr.getModule(), TypeIdx, Off));
  return {};
}

Expect<void>
Executor::runStructSetOp(Runtime::StackManager &StackMgr,
                         const uint32_t TypeIdx, const uint32_t Off,
                         const AST::Instruction Instr) const noexcept {
  const auto [Val, Ref] = StackMgr.pops<ValVariant, RefVariant>();
  EXPECTED_TRY(structSet(StackMgr.getModule(), Ref, Val, TypeIdx, Off)
                   .map_error([&](auto E) { return logError(E, Instr); }));
  return {};
}

Expect<void>
Executor::runArrayNewOp(Runtime::StackManager &StackMgr, const uint32_t TypeIdx,
                        const ArrayInit Init, uint32_t Length,
                        const AST::Instruction Instr) const noexcept {
  StackMgr.getRegistration().getController().autoCollect();
  auto Report = [&](auto E) { return logError(E, Instr); };
  if (Init == ArrayInit::Repeat) {
    const auto Val = StackMgr.peekTop<ValVariant>();
    EXPECTED_TRY(auto Ref,
                 arrayNew(StackMgr.getModule(), TypeIdx, Length, Init, {Val})
                     .map_error(Report));
    StackMgr.emplaceTop(std::move(Ref));
    return {};
  }
  const uint32_t N = Init == ArrayInit::Fixed ? Length : 0;
  EXPECTED_TRY(auto Ref, arrayNew(StackMgr.getModule(), TypeIdx, Length, Init,
                                  StackMgr.getTopSpan(N))
                             .map_error(Report));
  StackMgr.dropTop(N);
  StackMgr.push(std::move(Ref));
  return {};
}

Expect<void>
Executor::runArrayNewDataOp(Runtime::StackManager &StackMgr,
                            const uint32_t TypeIdx, const uint32_t DataIdx,
                            const AST::Instruction Instr) const noexcept {
  StackMgr.getRegistration().getController().autoCollect();
  const uint32_t Length = StackMgr.pop<uint32_t>();
  const uint32_t Start = StackMgr.peekTop<uint32_t>();
  EXPECTED_TRY(
      auto Ref,
      arrayNewData(StackMgr.getModule(), TypeIdx, DataIdx, Start, Length)
          .map_error([&](auto E) {
            auto *DataInst = getDataInstByIdx(StackMgr.getModule(), DataIdx);
            const uint32_t BSize =
                getArrayStorageTypeByIdx(StackMgr.getModule(), TypeIdx)
                    .getBitWidth() /
                8;
            return logError(E, Instr, [&]() {
              return logMemoryOOB(E, *DataInst, Start, BSize * Length);
            });
          }));
  StackMgr.emplaceTop<RefVariant>(std::move(Ref));
  return {};
}

Expect<void>
Executor::runArrayNewElemOp(Runtime::StackManager &StackMgr,
                            const uint32_t TypeIdx, const uint32_t ElemIdx,
                            const AST::Instruction Instr) const noexcept {
  StackMgr.getRegistration().getController().autoCollect();
  // Here and below, std::tie with pre-declared locals instead of structured
  // bindings: C++17 lambdas (the map_error callbacks) cannot capture them.
  uint32_t Length, Start;
  std::tie(Length, Start) = StackMgr.popsPeekTop<uint32_t, uint32_t>();
  EXPECTED_TRY(
      auto Ref,
      arrayNewElem(StackMgr.getModule(), TypeIdx, ElemIdx, Start, Length)
          .map_error([&](auto E) {
            auto *ElemInst = getElemInstByIdx(StackMgr.getModule(), ElemIdx);
            return logError(E, Instr, [&]() {
              return logTableOOB(E, *ElemInst, Start, Length);
            });
          }));
  StackMgr.emplaceTop(std::move(Ref));
  return {};
}

Expect<void> Executor::runArrayGetOp(Runtime::StackManager &StackMgr,
                                     const uint32_t TypeIdx,
                                     const AST::Instruction Instr,
                                     const bool IsSigned) const noexcept {
  uint32_t Idx;
  RefVariant Ref;
  std::tie(Idx, Ref) = StackMgr.popsPeekTop<uint32_t, RefVariant>();
  EXPECTED_TRY(auto Val,
               arrayGet(StackMgr.getModule(), Ref, TypeIdx, Idx, IsSigned)
                   .map_error([&](auto E) {
                     return logError(E, Instr, [&]() {
                       return logArrayOOB(E, Idx, 1, Ref);
                     });
                   }));
  StackMgr.dropTop(1);
  StackMgr.pushTyped(Val,
                     getArrayStorageTypeByIdx(StackMgr.getModule(), TypeIdx));
  return {};
}

Expect<void>
Executor::runArraySetOp(Runtime::StackManager &StackMgr, const uint32_t TypeIdx,
                        const AST::Instruction Instr) const noexcept {
  ValVariant Val;
  uint32_t Idx;
  RefVariant Ref;
  std::tie(Val, Idx, Ref) = StackMgr.pops<ValVariant, uint32_t, RefVariant>();
  EXPECTED_TRY(arraySet(StackMgr.getModule(), Ref, Val, TypeIdx, Idx)
                   .map_error([&](auto E) {
                     return logError(E, Instr, [&]() {
                       return logArrayOOB(E, Idx, 1, Ref);
                     });
                   }));
  return {};
}

Expect<void>
Executor::runArrayLenOp(Runtime::StackManager &StackMgr,
                        const AST::Instruction Instr) const noexcept {
  const auto Ref = StackMgr.peekTop<RefVariant>();
  EXPECTED_TRY(auto Len, arrayLen(Ref).map_error(
                             [&](auto E) { return logError(E, Instr); }));
  StackMgr.emplaceTop(std::move(Len));
  return {};
}

Expect<void>
Executor::runArrayFillOp(Runtime::StackManager &StackMgr,
                         const uint32_t TypeIdx,
                         const AST::Instruction Instr) const noexcept {
  uint32_t Cnt;
  ValVariant Val;
  uint32_t Idx;
  RefVariant Ref;
  std::tie(Cnt, Val, Idx, Ref) =
      StackMgr.pops<uint32_t, ValVariant, uint32_t, RefVariant>();
  EXPECTED_TRY(arrayFill(StackMgr.getModule(), Ref, Val, TypeIdx, Idx, Cnt)
                   .map_error([&](auto E) {
                     return logError(E, Instr, [&]() {
                       return logArrayOOB(E, Idx, Cnt, Ref);
                     });
                   }));
  return {};
}

Expect<void>
Executor::runArrayCopyOp(Runtime::StackManager &StackMgr,
                         const uint32_t DstTypeIdx, const uint32_t SrcTypeIdx,
                         const AST::Instruction Instr) const noexcept {
  uint32_t Cnt;
  uint32_t SrcIdx;
  RefVariant SrcRef;
  uint32_t DstIdx;
  RefVariant DstRef;
  std::tie(Cnt, SrcIdx, SrcRef, DstIdx, DstRef) =
      StackMgr.pops<uint32_t, uint32_t, RefVariant, uint32_t, RefVariant>();
  EXPECTED_TRY(arrayCopy(StackMgr.getModule(), DstRef, DstTypeIdx, DstIdx,
                         SrcRef, SrcTypeIdx, SrcIdx, Cnt)
                   .map_error([&](auto E) {
                     return logError(E, Instr, [&]() {
                       return logDoubleArrayOOB(E, SrcIdx, Cnt, SrcRef, DstIdx,
                                                Cnt, DstRef);
                     });
                   }));
  return {};
}

Expect<void>
Executor::runArrayInitDataOp(Runtime::StackManager &StackMgr,
                             const uint32_t TypeIdx, const uint32_t DataIdx,
                             const AST::Instruction Instr) const noexcept {
  uint32_t Cnt;
  uint32_t SrcIdx;
  uint32_t DstIdx;
  RefVariant Ref;
  std::tie(Cnt, SrcIdx, DstIdx, Ref) =
      StackMgr.pops<uint32_t, uint32_t, uint32_t, RefVariant>();
  EXPECTED_TRY(
      arrayInitData(StackMgr.getModule(), Ref, TypeIdx, DataIdx, DstIdx, SrcIdx,
                    Cnt)
          .map_error([&](auto E) {
            auto *DataInst = getDataInstByIdx(StackMgr.getModule(), DataIdx);
            const uint32_t BSize =
                getArrayStorageTypeByIdx(StackMgr.getModule(), TypeIdx)
                    .getBitWidth() /
                8;
            return logError(
                E, Instr, [&]() { return logArrayOOB(E, DstIdx, Cnt, Ref); },
                [&]() {
                  return logMemoryOOB(E, *DataInst, SrcIdx, Cnt * BSize);
                });
          }));
  return {};
}

Expect<void>
Executor::runArrayInitElemOp(Runtime::StackManager &StackMgr,
                             const uint32_t TypeIdx, const uint32_t ElemIdx,
                             const AST::Instruction Instr) const noexcept {
  uint32_t Cnt;
  uint32_t SrcIdx;
  uint32_t DstIdx;
  RefVariant Ref;
  std::tie(Cnt, SrcIdx, DstIdx, Ref) =
      StackMgr.pops<uint32_t, uint32_t, uint32_t, RefVariant>();
  EXPECTED_TRY(
      arrayInitElem(StackMgr.getModule(), Ref, TypeIdx, ElemIdx, DstIdx, SrcIdx,
                    Cnt)
          .map_error([&](auto E) {
            auto *ElemInst = getElemInstByIdx(StackMgr.getModule(), ElemIdx);
            return logError(
                E, Instr, [&]() { return logArrayOOB(E, DstIdx, Cnt, Ref); },
                [&]() { return logTableOOB(E, *ElemInst, SrcIdx, Cnt); });
          }));
  return {};
}

Expect<void> Executor::runRefTestOp(Runtime::StackManager &StackMgr,
                                    const AST::Instruction Instr,
                                    const bool IsCast) const noexcept {
  const auto Ref = StackMgr.peekTop<RefVariant>();
  if (Runtime::Matcher::matchRef(StackMgr.getModule(), Instr.getValType(),
                                 Ref)) {
    if (!IsCast) {
      StackMgr.emplaceTop<uint32_t>(1U);
    }
  } else {
    if (IsCast) {
      spdlog::error(ErrCode::Value::CastFailed);
      const ValType Got =
          Ref.isNull()
              ? ValType(TypeCode::RefNull,
                        toBottomType(StackMgr.getModule(), Instr.getValType()))
              : ValType(TypeCode::Ref,
                        Runtime::Matcher::getHeapTypeCode(Ref).value_or(
                            TypeCode::NullRef));
      spdlog::error(ErrInfo::InfoMismatch(Instr.getValType(), Got));
      spdlog::error(
          ErrInfo::InfoInstruction(Instr.getOpCode(), Instr.getOffset()));
      return Unexpect(ErrCode::Value::CastFailed);
    } else {
      StackMgr.emplaceTop<uint32_t>(0U);
    }
  }
  return {};
}

Expect<void>
Executor::runRefI31Op(Runtime::StackManager &StackMgr) const noexcept {
  StackMgr.emplaceTop(RefVariant::makeI31(StackMgr.peekTop<uint32_t>()));
  return {};
}

Expect<void> Executor::runI31GetOp(Runtime::StackManager &StackMgr,
                                   const AST::Instruction Instr,
                                   const bool IsSigned) const noexcept {
  const auto Payload = StackMgr.peekTop<RefVariant>().getI31();
  if (!Payload) {
    return Unexpect(logError(ErrCode::Value::AccessNullI31, Instr));
  }
  uint32_t RefNum = *Payload;
  if (IsSigned) {
    RefNum = (RefNum ^ 0x40000000U) - 0x40000000U;
  }
  StackMgr.emplaceTop(RefNum);
  return {};
}

Expect<RefVariant>
Executor::structNew(const Runtime::Instance::ModuleInstance *ModInst,
                    const uint32_t TypeIdx,
                    Span<const ValVariant> Args) const noexcept {
  const auto &CompType = getCompositeTypeByIdx(ModInst, TypeIdx);
  const auto &FieldTypes = CompType.getFieldTypes();
  const auto N = static_cast<uint32_t>(FieldTypes.size());
  const uint32_t TypeId = ModInst->getCanonicalTypeId(TypeIdx);
  const auto Layout =
      Runtime::CanonicalTypeTable::getGlobal().getStructLayout(TypeId);
  const auto Positions = Layout.FieldPositions;
  assuming(Positions.size() == N);
  assuming(Args.empty() || Args.size() == N);
  EXPECTED_TRY(auto Slot, reserveObject(Runtime::HeapKind::Struct, TypeId, 0,
                                        Layout.PayloadSize));
  EXPECTED_TRY(uint8_t *Fields,
               getFieldSpan(Slot.getDataView(), 0, Layout.PayloadSize));
  for (uint32_t I = 0; I < N; I++) {
    const auto &VType = FieldTypes[I].getStorageType();
    if (!Args.empty()) {
      initField(Fields + Positions[I], VType, Args[I]);
    } else if (VType.isRefType()) {
      initField(Fields + Positions[I], VType, RefVariant());
    }
  }
  return getAllocator().publish(std::move(Slot));
}

Expect<Executor::StructField>
Executor::getStructField(const Runtime::Instance::ModuleInstance *ModInst,
                         const RefVariant &Ref, const uint32_t TypeIdx,
                         const uint32_t Off) const noexcept {
  EXPECTED_TRY(const auto View,
               getDataView(ModInst, Ref, Runtime::HeapKind::Struct, TypeIdx));
  const auto &VType = getStructStorageTypeByIdx(ModInst, TypeIdx, Off);
  const auto Positions =
      Runtime::CanonicalTypeTable::getGlobal()
          .getStructLayout(ModInst->getCanonicalTypeId(TypeIdx))
          .FieldPositions;
  assuming(Off < Positions.size());
  EXPECTED_TRY(uint8_t *Addr,
               getFieldSpan(View, Positions[Off],
                            Runtime::CanonicalTypeTable::getFieldSize(VType)));
  return StructField{VType, Addr};
}

Expect<ValVariant>
Executor::structGet(const Runtime::Instance::ModuleInstance *ModInst,
                    const RefVariant Ref, const uint32_t TypeIdx,
                    const uint32_t Off, const bool IsSigned) const noexcept {
  EXPECTED_TRY(const auto Field, getStructField(ModInst, Ref, TypeIdx, Off));
  return readField(Field.Addr, Field.Type, IsSigned);
}

Expect<void>
Executor::structSet(const Runtime::Instance::ModuleInstance *ModInst,
                    const RefVariant Ref, const ValVariant Val,
                    const uint32_t TypeIdx, const uint32_t Off) const noexcept {
  EXPECTED_TRY(const auto Field, getStructField(ModInst, Ref, TypeIdx, Off));
  writeField(Field.Addr, Field.Type, Val);
  return {};
}

namespace {

/// Checked span of all elements of the new array that `View` shows.
Expect<uint8_t *> getNewElems(const Runtime::RefHeap::DataView &View,
                              const uint32_t Length,
                              const uint32_t ElemSize) noexcept {
  return getFieldSpan(View, 0, static_cast<uint64_t>(Length) * ElemSize);
}

} // namespace

Expect<RefVariant>
Executor::arrayNew(const Runtime::Instance::ModuleInstance *ModInst,
                   const uint32_t TypeIdx, const uint32_t Length,
                   const ArrayInit Init,
                   Span<const ValVariant> Args) const noexcept {
  const auto &VType = getArrayStorageTypeByIdx(ModInst, TypeIdx);
  const uint32_t ElemSize = Runtime::CanonicalTypeTable::getFieldSize(VType);
  EXPECTED_TRY(auto Slot, reserveArray(*ModInst, TypeIdx, Length, ElemSize));
  EXPECTED_TRY(uint8_t *Elems,
               getNewElems(Slot.getDataView(), Length, ElemSize));
  switch (Init) {
  case ArrayInit::Default:
    assuming(Args.empty());
    if (VType.isRefType()) {
      for (uint32_t I = 0; I < Length; I++) {
        initField(Elems + static_cast<size_t>(I) * ElemSize, VType,
                  RefVariant());
      }
    }
    break;
  case ArrayInit::Repeat:
    assuming(Args.size() == 1);
    if (VType.isRefType()) {
      const auto Ref = Args[0].get<RefVariant>();
      markStored(Ref);
      for (uint32_t I = 0; I < Length; I++) {
        initRef(Elems + static_cast<size_t>(I) * ElemSize, Ref);
      }
    } else {
      fillNumbers(Elems, VType, ElemSize, Length, Args[0]);
    }
    break;
  case ArrayInit::Fixed:
    assuming(Args.size() == Length);
    for (uint32_t I = 0; I < Length; I++) {
      initField(Elems + static_cast<size_t>(I) * ElemSize, VType, Args[I]);
    }
    break;
  }
  return getAllocator().publish(std::move(Slot));
}

Expect<RefVariant>
Executor::arrayNewData(const Runtime::Instance::ModuleInstance *ModInst,
                       const uint32_t TypeIdx, const uint32_t DataIdx,
                       const uint32_t Start,
                       const uint32_t Length) const noexcept {
  const auto &VType = getArrayStorageTypeByIdx(ModInst, TypeIdx);
  const uint32_t BSize = VType.getBitWidth() / 8;
  auto *DataInst = getDataInstByIdx(ModInst, DataIdx);
  assuming(DataInst);
  EXPECTED_TRY(readSegment(*DataInst, Start, Length, BSize,
                           [](const uint8_t *) noexcept {}));
  EXPECTED_TRY(auto Slot, reserveArray(*ModInst, TypeIdx, Length, BSize));
  EXPECTED_TRY(uint8_t *Elems, getNewElems(Slot.getDataView(), Length, BSize));
  // Another thread can drop the segment while the reservation waits.
  EXPECTED_TRY(readSegment(*DataInst, Start, Length, BSize,
                           [&](const uint8_t *Src) noexcept {
                             copySegment(Elems, Src, Length, BSize);
                           }));
  return getAllocator().publish(std::move(Slot));
}

Expect<RefVariant>
Executor::arrayNewElem(const Runtime::Instance::ModuleInstance *ModInst,
                       const uint32_t TypeIdx, const uint32_t ElemIdx,
                       const uint32_t Start,
                       const uint32_t Length) const noexcept {
  auto *ElemInst = getElemInstByIdx(ModInst, ElemIdx);
  assuming(ElemInst);
  EXPECTED_TRY(readSegment(*ElemInst, Start, Length,
                           [](const RefVariant *) noexcept {}));
  constexpr auto ElemSize = static_cast<uint32_t>(sizeof(RefVariant));
  EXPECTED_TRY(auto Slot, reserveArray(*ModInst, TypeIdx, Length, ElemSize));
  EXPECTED_TRY(uint8_t *Elems,
               getNewElems(Slot.getDataView(), Length, ElemSize));
  // Another thread can drop the segment while the reservation waits.
  EXPECTED_TRY(readSegment(
      *ElemInst, Start, Length, [&](const RefVariant *Src) noexcept {
        for (size_t I = 0; I < Length; I++) {
          const auto Ref = Runtime::RefSlot::loadRef(Src[I]);
          markStored(Ref);
          initRef(Elems + I * ElemSize, Ref);
        }
      }));
  return getAllocator().publish(std::move(Slot));
}

Expect<uint32_t> Executor::arrayLen(const RefVariant &Ref) const noexcept {
  EXPECTED_TRY(const auto View, getDataView(Ref, Runtime::HeapKind::Array));
  return View.getHeader().Length;
}

namespace {

/// Checked span of `Cnt` elements of `ElemSize` bytes from `Idx` in the array
/// of `View`.
Expect<uint8_t *> getElemSpan(const Runtime::RefHeap::DataView &View,
                              const uint32_t Idx, const uint32_t Cnt,
                              const uint32_t ElemSize) noexcept {
  if (static_cast<uint64_t>(Idx) + static_cast<uint64_t>(Cnt) >
      View.getHeader().Length) {
    return Unexpect(ErrCode::Value::ArrayOutOfBounds);
  }
  return getFieldSpan(View, static_cast<uint64_t>(Idx) * ElemSize,
                      static_cast<uint64_t>(Cnt) * ElemSize);
}

} // namespace

Expect<ValVariant>
Executor::arrayGet(const Runtime::Instance::ModuleInstance *ModInst,
                   const RefVariant &Ref, const uint32_t TypeIdx,
                   const uint32_t Idx, const bool IsSigned) const noexcept {
  EXPECTED_TRY(const auto View,
               getDataView(ModInst, Ref, Runtime::HeapKind::Array, TypeIdx));
  const auto &VType = getArrayStorageTypeByIdx(ModInst, TypeIdx);
  EXPECTED_TRY(const uint8_t *Elem,
               getElemSpan(View, Idx, 1,
                           Runtime::CanonicalTypeTable::getFieldSize(VType)));
  return readField(Elem, VType, IsSigned);
}

Expect<void>
Executor::arraySet(const Runtime::Instance::ModuleInstance *ModInst,
                   const RefVariant &Ref, const ValVariant &Val,
                   const uint32_t TypeIdx, const uint32_t Idx) const noexcept {
  EXPECTED_TRY(const auto View,
               getDataView(ModInst, Ref, Runtime::HeapKind::Array, TypeIdx));
  const auto &VType = getArrayStorageTypeByIdx(ModInst, TypeIdx);
  EXPECTED_TRY(uint8_t *Elem,
               getElemSpan(View, Idx, 1,
                           Runtime::CanonicalTypeTable::getFieldSize(VType)));
  writeField(Elem, VType, Val);
  return {};
}

Expect<void>
Executor::arrayFill(const Runtime::Instance::ModuleInstance *ModInst,
                    const RefVariant &Ref, const ValVariant &Val,
                    const uint32_t TypeIdx, const uint32_t Idx,
                    const uint32_t Cnt) const noexcept {
  EXPECTED_TRY(const auto View,
               getDataView(ModInst, Ref, Runtime::HeapKind::Array, TypeIdx));
  const auto &VType = getArrayStorageTypeByIdx(ModInst, TypeIdx);
  const uint32_t ElemSize = Runtime::CanonicalTypeTable::getFieldSize(VType);
  EXPECTED_TRY(uint8_t *Elems, getElemSpan(View, Idx, Cnt, ElemSize));
  if (VType.isRefType()) {
    const auto Value = Val.get<RefVariant>();
    markStored(Value);
    auto &Alloc = getAllocator();
    Runtime::RefSlot::fill(
        getRefSlot(Elems), Value.getOffset(), Cnt, isMarking(Alloc),
        [&Alloc](uint64_t Old) noexcept { Alloc.shade(Old); });
  } else {
    fillNumbers(Elems, VType, ElemSize, Cnt, Val);
  }
  return {};
}

Expect<void> Executor::arrayInitData(
    const Runtime::Instance::ModuleInstance *ModInst, const RefVariant &Ref,
    const uint32_t TypeIdx, const uint32_t DataIdx, const uint32_t DstIdx,
    const uint32_t SrcIdx, const uint32_t Cnt) const noexcept {
  EXPECTED_TRY(const auto View,
               getDataView(ModInst, Ref, Runtime::HeapKind::Array, TypeIdx));
  const auto &VType = getArrayStorageTypeByIdx(ModInst, TypeIdx);
  const uint32_t BSize = VType.getBitWidth() / 8;
  EXPECTED_TRY(uint8_t *Elems, getElemSpan(View, DstIdx, Cnt, BSize));
  auto *DataInst = getDataInstByIdx(ModInst, DataIdx);
  assuming(DataInst);
  return readSegment(*DataInst, SrcIdx, Cnt, BSize,
                     [&](const uint8_t *Src) noexcept {
                       copySegment(Elems, Src, Cnt, BSize);
                     });
}

Expect<void> Executor::arrayInitElem(
    const Runtime::Instance::ModuleInstance *ModInst, const RefVariant &Ref,
    const uint32_t TypeIdx, const uint32_t ElemIdx, const uint32_t DstIdx,
    const uint32_t SrcIdx, const uint32_t Cnt) const noexcept {
  EXPECTED_TRY(const auto View,
               getDataView(ModInst, Ref, Runtime::HeapKind::Array, TypeIdx));
  EXPECTED_TRY(uint8_t *Elems,
               getElemSpan(View, DstIdx, Cnt,
                           static_cast<uint32_t>(sizeof(RefVariant))));
  auto *ElemInst = getElemInstByIdx(ModInst, ElemIdx);
  assuming(ElemInst);
  return readSegment(
      *ElemInst, SrcIdx, Cnt, [&](const RefVariant *Src) noexcept {
        auto &Alloc = getAllocator();
        Runtime::RefSlot::copy(
            getRefSlot(Elems), Src, Cnt, isMarking(Alloc),
            [&Alloc](uint64_t Old) noexcept { Alloc.shade(Old); },
            [](uint64_t New) noexcept {
              RefVariant Stored;
              *Runtime::RefSlot::word(Stored) = New;
              markStored(Stored);
            });
      });
}

Expect<void>
Executor::arrayCopy(const Runtime::Instance::ModuleInstance *ModInst,
                    const RefVariant &DstRef, const uint32_t DstTypeIdx,
                    const uint32_t DstIdx, const RefVariant &SrcRef,
                    const uint32_t SrcTypeIdx, const uint32_t SrcIdx,
                    const uint32_t Cnt) const noexcept {
  EXPECTED_TRY(
      const auto SrcView,
      getDataView(ModInst, SrcRef, Runtime::HeapKind::Array, SrcTypeIdx));
  EXPECTED_TRY(
      const auto DstView,
      getDataView(ModInst, DstRef, Runtime::HeapKind::Array, DstTypeIdx));
  const auto &VType = getArrayStorageTypeByIdx(ModInst, DstTypeIdx);
  const uint32_t ElemSize = Runtime::CanonicalTypeTable::getFieldSize(VType);
  assuming(ElemSize == Runtime::CanonicalTypeTable::getFieldSize(
                           getArrayStorageTypeByIdx(ModInst, SrcTypeIdx)));
  EXPECTED_TRY(uint8_t *Src, getElemSpan(SrcView, SrcIdx, Cnt, ElemSize));
  EXPECTED_TRY(uint8_t *Dst, getElemSpan(DstView, DstIdx, Cnt, ElemSize));
  if (!VType.isRefType()) {
    std::memmove(Dst, Src, static_cast<size_t>(Cnt) * ElemSize);
    return {};
  }
  auto &Alloc = getAllocator();
  Runtime::RefSlot::copy(
      getRefSlot(Dst), getRefSlot(Src), Cnt, isMarking(Alloc),
      [&Alloc](uint64_t Old) noexcept { Alloc.shade(Old); },
      [](uint64_t) noexcept {});
  return {};
}

} // namespace Executor
} // namespace WasmEdge
