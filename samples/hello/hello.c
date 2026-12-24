// Freestanding x86-64 Windows program exercising the loader, HLE table, heap and TEB.
// See build.sh. No CRT and no Windows SDK are needed.
typedef unsigned int DWORD;
typedef unsigned long long U64;
#define IMPORT __declspec(dllimport)

IMPORT void* GetStdHandle(DWORD which);
IMPORT int WriteFile(void* file, const void* data, DWORD size, DWORD* written, void* overlapped);
IMPORT void* GetProcessHeap(void);
IMPORT void* HeapAlloc(void* heap, DWORD flags, U64 size);
IMPORT int HeapFree(void* heap, DWORD flags, void* block);
IMPORT DWORD GetCurrentThreadId(void);
IMPORT __declspec(noreturn) void ExitProcess(DWORD code);

static const char* const kLines[] = {"Hello from guest x86-64 code\r\n", "TEB agrees: "};

static DWORD length(const char* text) {
    DWORD n = 0;
    while (text[n]) ++n;
    return n;
}

static void print(const char* text) {
    DWORD written = 0;
    WriteFile(GetStdHandle((DWORD)-11), text, length(text), &written, 0);
    if (written != length(text)) ExitProcess(1);
}

static char* formatDecimal(char* end, U64 value) {
    *--end = 0;
    do {
        *--end = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    return end;
}

void start(void) {
    print(kLines[0]);

    U64 tebThreadId;
    __asm__("movq %%gs:0x48, %0" : "=r"(tebThreadId));
    print(kLines[1]);
    print(tebThreadId == GetCurrentThreadId() ? "yes\r\n" : "no\r\n");

    // Sieve of Eratosthenes on the guest heap.
    enum { kLimit = 100000 };
    unsigned char* composite = HeapAlloc(GetProcessHeap(), 8, kLimit);
    U64 count = 0;
    for (U64 i = 2; i < kLimit; ++i) {
        if (composite[i]) continue;
        ++count;
        for (U64 j = i * i; j < kLimit; j += i) composite[j] = 1;
    }
    HeapFree(GetProcessHeap(), 0, composite);

    char buffer[32];
    print("primes below 100000: ");
    print(formatDecimal(buffer + sizeof buffer, count));
    print("\r\n");
    ExitProcess(count == 9592 ? 0 : 2);
}
