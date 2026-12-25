// Opens a window and prints the keyboard and mouse messages it receives. Escape closes it.
#include "sample.hpp"

#include <windowsx.h>

namespace {

void printNumber(int value) {
    char text[12];
    int at = sizeof(text) - 1;
    text[at] = 0;
    unsigned rest = value < 0 ? 0u - static_cast<unsigned>(value) : static_cast<unsigned>(value);
    do {
        text[--at] = static_cast<char>('0' + rest % 10);
        rest /= 10;
    } while (rest != 0);
    if (value < 0) {
        text[--at] = '-';
    }
    print(text + at);
}

void printPosition(const char* what, LPARAM lParam) {
    print(what);
    print(" at ");
    printNumber(GET_X_LPARAM(lParam));
    print(",");
    printNumber(GET_Y_LPARAM(lParam));
    print("\r\n");
}

void printKey(const char* what, WPARAM key) {
    print(what);
    print(" ");
    printHex(static_cast<unsigned>(key));
    print((GetKeyState(VK_SHIFT) & 0x8000) != 0 ? " with shift\r\n" : "\r\n");
}

LRESULT CALLBACK windowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_KEYDOWN:
        printKey((HIWORD(lParam) & KF_REPEAT) != 0 ? "key repeat" : "key down", wParam);
        if (wParam == VK_ESCAPE) {
            DestroyWindow(window);
        }
        return 0;
    case WM_KEYUP:
        printKey("key up", wParam);
        return 0;
    case WM_CHAR: {
        const char text[] = {static_cast<char>(wParam), 0};
        print("typed ");
        print(wParam >= ' ' && wParam <= '~' ? text : "a control or non-ASCII character");
        print("\r\n");
        return 0;
    }
    case WM_MOUSEMOVE:
        printPosition((wParam & MK_LBUTTON) != 0 ? "drag" : "move", lParam);
        return 0;
    case WM_LBUTTONDOWN:
        printPosition("left button down", lParam);
        return 0;
    case WM_LBUTTONUP:
        printPosition("left button up", lParam);
        return 0;
    case WM_LBUTTONDBLCLK:
        printPosition("double-click", lParam);
        return 0;
    case WM_RBUTTONDOWN:
        printPosition("right button down", lParam);
        return 0;
    case WM_RBUTTONUP:
        printPosition("right button up", lParam);
        return 0;
    case WM_MOUSEWHEEL:
        print("wheel ");
        printNumber(GET_WHEEL_DELTA_WPARAM(wParam));
        print("\r\n");
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(window, message, wParam, lParam);
    }
}

} // namespace

extern "C" void start() {
    WNDCLASSW windowClass = {};
    windowClass.style = CS_DBLCLKS;
    windowClass.lpfnWndProc = windowProcedure;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpszClassName = L"WindowInput";
    RegisterClassW(&windowClass);
    if (CreateWindowExW(0, windowClass.lpszClassName, L"MacX input",
                        WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 640, 360, nullptr, nullptr,
                        windowClass.hInstance, nullptr) == nullptr) {
        print("CreateWindowExW failed\r\n");
        ExitProcess(1);
    }
    print("ready: click the viewport and press keys, Escape to quit\r\n");
    MSG message = {};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    print("closed\r\n");
    ExitProcess(static_cast<UINT>(message.wParam));
}
