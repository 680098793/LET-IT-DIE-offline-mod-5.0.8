// Safe memory access + fault-tolerant engine call for the MinGW build.
//  - reads/writes are validated with VirtualQuery before touching memory;
//  - engine calls (ProcessEvent) run under a vectored-exception-handler longjmp guard.
#include <windows.h>
#include <csetjmp>
#include <cstdint>
#include <cstddef>
#include "seh_ops.h"

namespace {
    thread_local jmp_buf* t_jmp = nullptr;

    LONG CALLBACK VehHandler(EXCEPTION_POINTERS*) {
        if (t_jmp) {
            jmp_buf* j = t_jmp;
            t_jmp = nullptr;
            longjmp(*j, 1);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }

    void EnsureVeh() {
        static bool once = AddVectoredExceptionHandler(1, VehHandler) != nullptr;
        (void)once;
    }

    bool RangeOk(uintptr_t a, size_t n, bool write) {
        if (!a) return false;
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((LPCVOID)a, &mbi, sizeof mbi)) return false;
        if (mbi.State != MEM_COMMIT) return false;
        if (mbi.Protect & PAGE_GUARD) return false;
        DWORD p = mbi.Protect & 0xFF;
        bool readable = p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_WRITECOPY ||
                        p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY;
        bool writable = p == PAGE_READWRITE || p == PAGE_WRITECOPY || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY;
        if (!readable) return false;
        if (write && !writable) return false;
        return (uintptr_t)mbi.BaseAddress + mbi.RegionSize >= a + n;
    }
}

bool SehRun(int kind, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, void* out, size_t cap) {
    switch (kind) {
    case 0:
        if (!RangeOk(a, sizeof(uintptr_t), false) || !RangeOk((uintptr_t)out, sizeof(uintptr_t), true)) return false;
        *(uintptr_t*)out = *(uintptr_t*)a;
        return true;
    case 1:
        if (!RangeOk(a, 4, false) || !RangeOk((uintptr_t)out, 4, true)) return false;
        *(int*)out = *(int*)a;
        return true;
    case 2:
        if (!RangeOk(a, 4, true)) return false;
        *(int*)a = (int)b;
        return true;
    case 3: {
        if (!RangeOk(a + 0x14, cap, false) || !RangeOk((uintptr_t)out, cap, true)) return false;
        char* dst = (char*)out;
        if (b & 1) {
            const wchar_t* w = (const wchar_t*)(a + 0x14);
            size_t i = 0;
            for (; i + 1 < cap && w[i]; ++i) dst[i] = (char)w[i];
            dst[i] = 0;
        } else {
            const char* s = (const char*)(a + 0x14);
            size_t i = 0;
            for (; i + 1 < cap && s[i]; ++i) dst[i] = s[i];
            dst[i] = 0;
        }
        return true;
    }
    case 5: {   // read engine FString (wchar_t* Data, int Num, int Max) into UTF-8
        uintptr_t data = 0;
        int num = 0;
        memcpy(&data, (void*)a, 8);
        memcpy(&num, (void*)(a + 8), 4);
        char* dst = (char*)out;
        if (!data || num <= 1) { dst[0] = 0; return true; }
        int n = WideCharToMultiByte(CP_UTF8, 0, (const wchar_t*)data, num - 1, dst, (int)cap - 1, nullptr, nullptr);
        if (n < 0) n = 0;
        if (n > (int)cap - 1) n = (int)cap - 1;
        dst[n] = 0;
        return true;
    }
    case 4: {
        EnsureVeh();
        jmp_buf jb;
        if (setjmp(jb) != 0) return false;
        t_jmp = &jb;
        using PE_t = void(__fastcall*)(void*, void*, void*, void*);
        ((PE_t)a)((void*)b, (void*)c, (void*)d, nullptr);
        t_jmp = nullptr;
        return true;
    }
    }
    return false;
}
