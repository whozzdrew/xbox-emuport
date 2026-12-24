// Runs a GuestProcess on a worker thread under the control of a debugger-style frontend.
#pragma once

#include "os_hle/guest_process.hpp"

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace macx::app {

class EmulatorSession {
public:
    enum class State {
        Empty,    // Nothing loaded.
        Paused,   // Can run or step.
        Running,
        Finished, // Exited, or stopped by a fault. Only reset() or load() continue from here.
    };

    struct Snapshot {
        State state = State::Empty;
        cpu::CpuState cpu;
        uint64_t instructions = 0;
        std::string status;          // One line for the status bar.
        std::string nextInstruction; // Disassembly at RIP. Empty while running.
        std::optional<uint32_t> exitCode;
    };

    // Prepares each new process before its image is loaded, for instance to add HLE functions.
    using ProcessSetup = std::function<void(os::GuestProcess&)>;

    explicit EmulatorSession(ProcessSetup setup = {});
    ~EmulatorSession();
    EmulatorSession(const EmulatorSession&) = delete;
    EmulatorSession& operator=(const EmulatorSession&) = delete;

    // Every method is safe to call from any thread.

    // Loads an executable, paused at its entry point. If this throws, the previous process is
    // still there, paused.
    void load(const std::string& path);
    void load(os::PeFile file);
    // Restarts the loaded executable from the beginning, paused. Does nothing if there is none.
    void reset();

    void run();   // Does nothing unless paused.
    void pause(); // Returns once the guest has stopped.
    void step();  // Executes one instruction. Does nothing unless paused.

    // Logs every instruction to the CPU channel. Takes effect within one time slice.
    void setTracing(bool enabled);

    // While running, refreshed once per time slice.
    Snapshot snapshot() const;

private:
    // Long enough that locking is negligible, short enough (milliseconds) for pause() to feel
    // immediate and the register view to look live.
    static constexpr uint64_t kSlice = 250'000;

    std::unique_ptr<os::GuestProcess> makeProcess(const os::PeFile& file);
    void workerMain();
    void pauseLocked(std::unique_lock<std::mutex>& lock);
    void applyTracing(); // Call with the lock held and the guest stopped.
    // Runs the guest and folds the outcome into snapshot_. The caller has exclusive use of
    // process_, either by holding the lock or by being the worker while state is Running.
    Snapshot execute(uint64_t maxInstructions, Snapshot next);
    void describePosition(Snapshot& snapshot) const;
    void guestOutput(std::string_view text);
    void flushGuestOutput();

    const ProcessSetup setup_;

    mutable std::mutex mutex_;
    std::condition_variable changed_;
    Snapshot snapshot_;
    bool pauseRequested_ = false;
    bool quit_ = false;
    bool tracing_ = false;
    std::optional<os::PeFile> file_;

    // Used by the worker without the lock while the state is Running, and under it otherwise.
    std::unique_ptr<os::GuestProcess> process_;
    bool traceInstalled_ = false;
    std::string partialLine_;

    std::thread worker_;
};

} // namespace macx::app
