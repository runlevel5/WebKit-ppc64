/*
 * Copyright (C) 2017 Apple Inc. All rights reserved.
 * Copyright (C) 2017 Yusuke Suzuki <utatane.tea@gmail.com>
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
#include <wtf/StackTrace.h>

#include <wtf/Assertions.h>
#include <wtf/PrintStream.h>
#include <wtf/StackBounds.h>
#include <wtf/Threading.h>
#include <wtf/StringPrintStream.h>

#if HAVE(DLADDR) || USE(LIBBACKTRACE)
#include <cxxabi.h>
#endif

#if USE(LIBBACKTRACE)
#include <string.h>
#include <wtf/NeverDestroyed.h>
#endif

#if CPU(PPC64) && OS(LINUX)
// The walk below reads other functions' stack frames, which ASan considers out of bounds.
SUPPRESS_ASAN
#endif
void WTFGetBacktrace(void** stack, int* size)
{
#if CPU(PPC64) && OS(LINUX)
    // glibc's backtrace() on PPC64 walks the ELFv2 back chain, which JIT and
    // LLInt frames do not maintain, and can fault. Walk it ourselves and stop
    // at the first frame that is not a strictly higher, 16-byte-aligned slot
    // inside this thread's stack, truncating the trace at JIT frames.
    int maxFrames = *size;
    int captured = 0;
    // Use the bounds WTF caches per thread: pthread_getattr_np parses /proc/self/maps for the main
    // thread, and exception scope verification captures a trace on every throw.
    const auto& stackBounds = WTF::Thread::currentSingleton().stack();
    void** frame = reinterpret_cast<void**>(__builtin_frame_address(0));
    while (captured < maxFrames && frame) {
        void** next = reinterpret_cast<void**>(*frame); // back chain
        if (next <= frame)
            break; // the back-chain must ascend (the stack grows down)
        if (reinterpret_cast<uintptr_t>(next) & 0xf)
            break; // frames are 16-byte aligned in ELFv2
        if (reinterpret_cast<uintptr_t>(next) - reinterpret_cast<uintptr_t>(frame) > (16u << 20))
            break; // an implausibly large gap means a bogus back-chain
        if (stackBounds.isEmpty() || reinterpret_cast<char*>(next + 3) > static_cast<char*>(stackBounds.origin()))
            break; // next[0..2] must lie within the stack
        // ELFv2 saves the return address (LR) at caller_sp + 16, i.e. next[2].
        stack[captured++] = next[2];
        frame = next;
    }
    *size = captured;
#elif HAVE(BACKTRACE)
    *size = backtrace(stack, *size);
#elif OS(WINDOWS)
    *size = RtlCaptureStackBackTrace(0, *size, stack, nullptr);
#else
    UNUSED_PARAM(stack);
    *size = 0;
#endif
}

namespace WTF {

#if USE(LIBBACKTRACE)
// libbacktrace invokes the error callback unconditionally, so it must not be null.
static void backtraceErrorCallback(void*, const char*, int)
{
}

static struct backtrace_state* backtraceState()
{
    static NeverDestroyed<struct backtrace_state*> backtraceState = backtrace_create_state(nullptr, 1, backtraceErrorCallback, nullptr);
    return backtraceState;
}

static void backtraceSyminfoCallback(void* data, uintptr_t, const char* symname, uintptr_t, uintptr_t)
{
    if (symname) {
        const char** symbol = static_cast<const char**>(data);
        *symbol = symname;
    }
}

static int backtraceFullCallback(void* data, uintptr_t, const char*, int, const char* function)
{
    if (function) {
        const char** symbol = static_cast<const char**>(data);
        *symbol = function;
    }
    return 0;
}

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN
char** symbolize(void* const* addresses, int size)
{
    struct backtrace_state* state = backtraceState();
    if (!state)
        return nullptr;

    char** symbols = static_cast<char**>(malloc(sizeof(char*) * size));

    for (int i = 0; i < size; ++i) {
        uintptr_t pc = reinterpret_cast<uintptr_t>(addresses[i]);
        const char* symbol = nullptr;

        // The symbol table is consulted first because it stores mangled names, which
        // demangle to fully qualified ones. The debug information only carries the
        // mangled name when the compiler emitted DW_AT_linkage_name, and the
        // -dwarf-linkage-names=Abstract option that we use to compile forces clang
        // to omit it for out-of-line definitions, leaving just the unqualified DW_AT_name.
        backtrace_syminfo(state, pc, backtraceSyminfoCallback, backtraceErrorCallback, &symbol);
        if (!symbol)
            backtrace_pcinfo(state, pc, backtraceFullCallback, backtraceErrorCallback, &symbol);

        if (symbol) {
            char* demangled = abi::__cxa_demangle(symbol, nullptr, nullptr, nullptr);
            if (demangled)
                symbols[i] = demangled;
            else
                symbols[i] = strdup(symbol);
        } else
            symbols[i] = strdup("???");
    }
    return symbols;
}
WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
#endif

std::unique_ptr<StackTrace> StackTrace::captureStackTrace(size_t maxFrames, size_t framesToSkip)
{
    static_assert(sizeof(StackTrace) == sizeof(void*) * 3);
    // We overwrite the memory of the two first skipped frames, m_stack[0] will hold the third one.
    static_assert(offsetof(StackTrace, m_stack) == sizeof(void*) * 2);

    maxFrames = std::max<size_t>(1, maxFrames);
    // Skip 2 additional frames i.e. StackTrace::captureStackTrace and WTFGetBacktrace.
    framesToSkip += 2;
    size_t capacity = maxFrames + framesToSkip;
    void** storage = static_cast<void**>(fastMalloc(capacity * sizeof(void*)));
    size_t size = 0;
    size_t initialFrame = 0;
    int capturedFrames = static_cast<int>(capacity);
    WTFGetBacktrace(storage, &capturedFrames);
    if (static_cast<size_t>(capturedFrames) > framesToSkip) {
        size = static_cast<size_t>(capturedFrames) - framesToSkip;
        initialFrame = framesToSkip - 2; 
    }
    return std::unique_ptr<StackTrace> { new (NotNull, storage) StackTrace(size, initialFrame) };
}

String StackTrace::toString() const
{
    StringPrintStream stream;
    dump(stream);
    return stream.toString();
}

auto StackTraceSymbolResolver::demangle(void* pc) -> std::optional<DemangleEntry>
{
#if HAVE(DLADDR)
    const char* mangledName = nullptr;
    const char* cxaDemangled = nullptr;
    Dl_info info;
    if (dladdr(pc, &info) && info.dli_sname)
        mangledName = info.dli_sname;
    if (mangledName) {
        int status = 0;
        cxaDemangled = abi::__cxa_demangle(mangledName, nullptr, nullptr, &status);
        UNUSED_PARAM(status);
    }
    if (mangledName || cxaDemangled)
        return DemangleEntry { mangledName, cxaDemangled };
#else
    UNUSED_PARAM(pc);
#endif
    return std::nullopt;
}

void StackTracePrinter::dump(PrintStream& out) const
{
WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN
    StackTraceSymbolResolver { m_stack }.forEach([&](int frameNumber, void* stackFrame, const char* name) {
        out.printf("%s%-3d %p %s\n", m_prefix ? m_prefix : "", frameNumber, stackFrame, name);
    });
WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
}

} // namespace WTF
