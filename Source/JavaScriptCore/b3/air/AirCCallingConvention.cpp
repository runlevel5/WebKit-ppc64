/*
 * Copyright (C) 2016-2017 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE. 
 */

#include "config.h"
#include "AirCCallingConvention.h"

#if ENABLE(B3_JIT)

#include "AirCCallSpecial.h"
#include "AirCode.h"
#include "B3BasicBlockInlines.h"
#include "B3BreakCriticalEdges.h"
#include "B3CCallValue.h"
#include "B3Procedure.h"
#include "B3ProcedureInlines.h"
#include "B3ValueInlines.h"

namespace JSC { namespace B3 { namespace Air {

namespace {

template<typename BankInfo>
void marshallCCallArgumentImpl(Vector<Arg>& result, unsigned& argumentCount, Value::OffsetType& stackOffset, Type childType)
{
    const auto registerCount = cCallArgumentRegisterCount(childType);

    if (argumentCount < BankInfo::numberOfArgumentRegisters) {
        for (unsigned i = 0; i < registerCount; i++)
            result.append(Tmp(BankInfo::toArgumentRegister(argumentCount++)));
        return;
    }

    unsigned slotSize, slotAlignment;
    if (isARM64() && isDarwin()) {
        // Arguments are packed to their natural alignment.
        slotSize = bytesForWidth(cCallArgumentRegisterWidth(childType));

        // but the logical stack slot uses the natural alignment of the argument
        slotAlignment = sizeofType(childType);

    } else {
        // On other platforms, arguments are always aligned to machine word
        // boundaries.
        slotSize = 8;
        slotAlignment = slotSize;
    }

    stackOffset = WTF::roundUpToMultipleOf(slotAlignment, stackOffset);
    for (unsigned i = 0; i < registerCount; i++) {
        result.append(Arg::callArg(stackOffset));
        stackOffset += slotSize;
    }
}


#if CPU(PPC64)
// ELFv2 assigns every argument one doubleword of the parameter save area by its
// position in the argument list, starting after the 32-byte linkage area at
// sp + 32. Positions 0-7 are also r3-r10: an integer argument takes the GPR of its
// position (FP arguments skip theirs) or, from position 8 on, its doubleword. FP
// arguments take f1-f13 in order, then their doubleword (a float in its low word).
static constexpr unsigned elfV2ArgumentGPRs = 8;
static constexpr unsigned elfV2ArgumentFPRs = 13;
static constexpr Value::OffsetType elfV2ParameterSaveAreaOffset = 32;

void marshallCCallArgumentELFv2(Vector<Arg>& result, unsigned& gpArgumentCount, unsigned& fpArgumentCount, bool& usesParameterSaveArea, Type childType)
{
    ASSERT(cCallArgumentRegisterCount(childType) == 1);
    unsigned position = gpArgumentCount + fpArgumentCount;
    Value::OffsetType slot = elfV2ParameterSaveAreaOffset + 8 * position;
    switch (bankForType(childType)) {
    case GP:
        if (position < elfV2ArgumentGPRs)
            result.append(Tmp(GPRInfo::toArgumentRegister(position)));
        else {
            result.append(Arg::callArg(slot));
            usesParameterSaveArea = true;
        }
        gpArgumentCount++;
        return;
    case FP:
        if (fpArgumentCount < elfV2ArgumentFPRs)
            result.append(Tmp(static_cast<FPRReg>(PPC64Registers::f1 + fpArgumentCount)));
        else {
            // A single-precision argument occupies the low-order word of its doubleword.
            result.append(Arg::callArg(childType == Float ? slot + static_cast<Value::OffsetType>(LowWordOffset) : slot));
            usesParameterSaveArea = true;
        }
        fpArgumentCount++;
        return;
    }
    RELEASE_ASSERT_NOT_REACHED();
}
#else
void marshallCCallArgument(Vector<Arg> &result, unsigned& gpArgumentCount, unsigned& fpArgumentCount, Value::OffsetType& stackOffset, Type childType)
{
    switch (bankForType(childType)) {
    case GP:
        marshallCCallArgumentImpl<GPRInfo>(result, gpArgumentCount, stackOffset, childType);
        return;
    case FP:
        marshallCCallArgumentImpl<FPRInfo>(result, fpArgumentCount, stackOffset, childType);
        return;
    }
    RELEASE_ASSERT_NOT_REACHED();
}
#endif

} // anonymous namespace

Vector<Arg> computeCCallingConvention(Code& code, CCallValue* value)
{
    Vector<Arg> result;
    result.append(Tmp(CCallSpecial::scratchRegister)); // For callee
    unsigned gpArgumentCount = 0;
    unsigned fpArgumentCount = 0;
#if CPU(PPC64)
    // The callee may store CR, LR and the TOC into the 32-byte linkage area at our
    // sp, so it is always reserved. A caller that passes anything in memory must
    // reserve the whole parameter save area, one doubleword per argument.
    bool usesParameterSaveArea = false;
    for (unsigned i = 1; i < value->numChildren(); ++i)
        marshallCCallArgumentELFv2(result, gpArgumentCount, fpArgumentCount, usesParameterSaveArea, value->child(i)->type());
    Value::OffsetType stackOffset = elfV2ParameterSaveAreaOffset;
    if (usesParameterSaveArea)
        stackOffset += 8 * (gpArgumentCount + fpArgumentCount);
#else
    Value::OffsetType stackOffset = 0;
    for (unsigned i = 1; i < value->numChildren(); ++i)
        marshallCCallArgument(result, gpArgumentCount, fpArgumentCount, stackOffset, value->child(i)->type());
#endif
    code.requestCallArgAreaSizeInBytes(WTF::roundUpToMultipleOf<stackAlignmentBytes()>(stackOffset));
    return result;
}

size_t cCallResultCount(Code& code, CCallValue* value)
{
    switch (value->type().kind()) {
    case Void:
        return 0;
    case Tuple:
        // We only support functions that return each parameter in its own register for now.
        UNUSED_PARAM(code);
        ASSERT(code.proc().resultCount(value->type()) == 2);
        ASSERT(code.proc().typeAtOffset(value->type(), 0).isInt());
        ASSERT(code.proc().typeAtOffset(value->type(), 1) == pointerType());
        return 2;
    default:
        return 1;

    }
}

size_t cCallArgumentRegisterCount(Type type)
{
    switch (type.kind()) {
    case Void:
        return 0;
    case Tuple:
        RELEASE_ASSERT_NOT_REACHED();
    default:
        return 1;
    }
}

Width cCallArgumentRegisterWidth(Type type)
{
    return widthForType(type);
}

Tmp cCallResult(Code& code, CCallValue* value, unsigned index)
{
    ASSERT(index < 2);
    switch (value->type().kind()) {
    case Void:
        return Tmp();
    case Int32:
        return Tmp(GPRInfo::returnValueGPR);
    case Int64:
        return Tmp(GPRInfo::returnValueGPR);
    case Float:
    case Double:
        ASSERT(!index);
        return Tmp(FPRInfo::returnValueFPR);
    case Tuple:
        ASSERT_UNUSED(code, code.proc().resultCount(value->type()) == 2);
        // We only support functions that return each parameter in its own register for now.
        ASSERT(code.proc().typeAtOffset(value->type(), 0).isInt());
        ASSERT(code.proc().typeAtOffset(value->type(), 1) == registerType());
        return index ? Tmp(GPRInfo::returnValueGPR2) : Tmp(GPRInfo::returnValueGPR);
    case V128:
        break;
    }

    RELEASE_ASSERT_NOT_REACHED();
    return Tmp();
}

Inst buildCCall(Code& code, Value* origin, const Vector<Arg>& arguments)
{
    Vector<Arg, 8> args;
    args.append(Arg::special(code.cCallSpecial()));
    args.append(arguments[0]);
    args.append(Tmp(GPRInfo::returnValueGPR));
    args.append(Tmp(GPRInfo::returnValueGPR2));
    args.append(Tmp(FPRInfo::returnValueFPR));
    for (unsigned i = 1; i < arguments.size(); ++i) {
        Arg arg = arguments[i];
        if (arg.isTmp())
            args.append(arg);
    }
    return Inst(Patch, origin, WTF::move(args));
}

Value* ArgumentValueList::makeCCallValue(B3::BasicBlock* block, Type type, Air::Arg arg) const
{
    RELEASE_ASSERT(arg.isTmp() && arg.tmp().isReg());
    Value* val = block->appendNew<ArgumentRegValue>(procedure, Origin(), arg.reg());
    if (type == Int32)
        val = block->appendNew<Value>(procedure, Trunc, Origin(), val);

    if (type == Float)
        val = block->appendNew<Value>(procedure, Trunc, Origin(), val);

    return val;
}

Value* ArgumentValueList::makeCCallValue(B3::BasicBlock* block, size_t idx) const
{
    unsigned firstUnderlyingArg = argUnderlyingCounts[idx];
    unsigned argCount = 0;
    if (idx + 1 < types.size())
        argCount = argUnderlyingCounts[idx + 1] - firstUnderlyingArg;
    else
        argCount = underlyingArgs.size() - firstUnderlyingArg;
    RELEASE_ASSERT(firstUnderlyingArg < underlyingArgs.size());
    RELEASE_ASSERT(firstUnderlyingArg + argCount <= underlyingArgs.size());

    switch (types[idx].kind()) {
    case Int32:
    case Float:
    case Double:
        RELEASE_ASSERT(argCount == 1);
        return makeCCallValue(block, types[idx], underlyingArgs[firstUnderlyingArg]);

    case Int64:
        RELEASE_ASSERT(argCount == sizeof(uint64_t) / sizeof(uintptr_t));
        return makeCCallValue(block, types[idx], underlyingArgs[firstUnderlyingArg]);

    default:
        RELEASE_ASSERT_NOT_REACHED();
        return nullptr;
    }
}

ArgumentValueList computeCCallArguments(Procedure& procedure, B3::BasicBlock* block, const Vector<Type>& types)
{
    Vector<Air::Arg> underlyingArgs;
    Vector<unsigned> argUnderlyingCounts;
    unsigned gpArgumentCount = 0;
    unsigned fpArgumentCount = 0;
#if CPU(PPC64)
    bool usesParameterSaveArea = false;
#else
    Value::OffsetType stackOffset = 0;
#endif

    for (auto type : types) {
        argUnderlyingCounts.append(underlyingArgs.size());
#if CPU(PPC64)
        marshallCCallArgumentELFv2(underlyingArgs, gpArgumentCount, fpArgumentCount, usesParameterSaveArea, type);
#else
        marshallCCallArgument(underlyingArgs, gpArgumentCount, fpArgumentCount, stackOffset, type);
#endif
    }

    return ArgumentValueList { procedure, block, types, WTF::move(underlyingArgs), WTF::move(argUnderlyingCounts) };
}

} } } // namespace JSC::B3::Air

#endif // ENABLE(B3_JIT)
