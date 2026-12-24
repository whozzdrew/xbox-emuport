// What the samples share in place of a C runtime.
#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

inline void print(const char* text) {
    DWORD length = 0;
    while (text[length] != 0) {
        ++length;
    }
    DWORD written = 0;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), text, length, &written, nullptr);
}

inline void printHex(unsigned value) {
    char text[] = "0x00000000";
    for (int i = 9; i > 1; --i, value >>= 4) {
        text[i] = "0123456789abcdef"[value & 15];
    }
    print(text);
}

inline void check(HRESULT result, const char* what) {
    if (FAILED(result)) {
        print(what);
        print(" failed: ");
        printHex(static_cast<unsigned>(result));
        print("\r\n");
        ExitProcess(1);
    }
}

// GCC calls these for large initializations and copies.
extern "C" inline __attribute__((used)) void* memset(void* target, int value, size_t size) {
    __asm__ volatile("rep stosb" : "+D"(target), "+c"(size) : "a"(value) : "memory");
    return target;
}
extern "C" inline __attribute__((used)) void* memcpy(void* target, const void* source,
                                                     size_t size) {
    void* const start = target;
    __asm__ volatile("rep movsb" : "+D"(target), "+S"(source), "+c"(size) : : "memory");
    return start;
}
