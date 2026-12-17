#pragma once
// Safe memory access helpers (MinGW/GCC has no MSVC __try/__except).
#include <cstdint>
#include <cstddef>

// kind: 0=read ptr, 1=read i32, 2=write i32, 3=copy FNameEntry name, 4=call ProcessEvent
bool SehRun(int kind, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, void* out, size_t cap);
