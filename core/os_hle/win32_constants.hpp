// Win32 ABI constants used by the HLE layer.
#pragma once

#include <cstdint>

namespace macx::os::win32 {

inline constexpr uint32_t kErrorSuccess = 0;
inline constexpr uint32_t kErrorInvalidHandle = 6;
inline constexpr uint32_t kErrorNotEnoughMemory = 8;
inline constexpr uint32_t kErrorInvalidParameter = 87;
inline constexpr uint32_t kErrorAlreadyExists = 183;
inline constexpr uint32_t kErrorInvalidAddress = 487;
inline constexpr uint32_t kErrorInvalidWindowHandle = 1400;
inline constexpr uint32_t kErrorCannotFindWindowClass = 1407;
inline constexpr uint32_t kErrorClassAlreadyExists = 1410;

inline constexpr uint64_t kInvalidHandle = ~uint64_t{0};

// Guest-visible handle values. Arbitrary, but multiples of four like real NT handles.
inline constexpr uint64_t kStdinHandle = 0x10;
inline constexpr uint64_t kStdoutHandle = 0x14;
inline constexpr uint64_t kStderrHandle = 0x18;
inline constexpr uint64_t kProcessHeapHandle = 0x20;

inline constexpr uint32_t kHeapZeroMemory = 0x8;

inline constexpr uint32_t kMemCommit = 0x1000;
inline constexpr uint32_t kMemReserve = 0x2000;
inline constexpr uint32_t kMemDecommit = 0x4000;
inline constexpr uint32_t kMemRelease = 0x8000;

inline constexpr uint32_t kPageNoAccess = 0x01;
inline constexpr uint32_t kPageReadOnly = 0x02;
inline constexpr uint32_t kPageReadWrite = 0x04;
inline constexpr uint32_t kPageExecute = 0x10;
inline constexpr uint32_t kPageExecuteRead = 0x20;
inline constexpr uint32_t kPageExecuteReadWrite = 0x40;

} // namespace macx::os::win32
