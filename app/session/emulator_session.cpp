#include "app/session/emulator_session.hpp"

#include "common/log.hpp"
#include "cpu_x86/decoder.hpp"

#include <cinttypes>
#include <exception>
#include <utility>

namespace macx::app {

EmulatorSession::EmulatorSession(ProcessSetup setup) : setup_(std::move(setup)) {
    worker_ = std::thread([this] { workerMain(); });
}

EmulatorSession::~EmulatorSession() {
    {
        std::unique_lock lock(mutex_);
        pauseLocked(lock);
        quit_ = true;
    }
    changed_.notify_all();
    worker_.join();
}

std::unique_ptr<os::GuestProcess> EmulatorSession::makeProcess(const os::PeFile& file) {
    auto process = std::make_unique<os::GuestProcess>();
    process->setConsoleSink([this](std::string_view text) { guestOutput(text); });
    if (setup_) {
        setup_(*process);
    }
    process->load(file);
    return process;
}

void EmulatorSession::load(const std::string& path) {
    load(os::PeFile::open(path));
}

void EmulatorSession::load(os::PeFile file) {
    std::unique_lock lock(mutex_);
    pauseLocked(lock);
    auto process = makeProcess(file); // May throw; nothing has changed yet.
    file_ = std::move(file);
    process_ = std::move(process);
    traceInstalled_ = false;
    partialLine_.clear();
    snapshot_ = Snapshot{};
    snapshot_.state = State::Paused;
    snapshot_.cpu = process_->state();
    snapshot_.status = file_->name() + ": paused at the entry point";
    describePosition(snapshot_);
}

void EmulatorSession::reset() {
    std::optional<os::PeFile> file;
    {
        std::lock_guard lock(mutex_);
        file = file_;
    }
    if (file) {
        load(std::move(*file));
    }
}

void EmulatorSession::run() {
    {
        std::lock_guard lock(mutex_);
        if (snapshot_.state != State::Paused) {
            return;
        }
        snapshot_.state = State::Running;
        snapshot_.status = file_->name() + ": running";
        snapshot_.nextInstruction.clear();
    }
    changed_.notify_all();
}

void EmulatorSession::pause() {
    std::unique_lock lock(mutex_);
    pauseLocked(lock);
}

void EmulatorSession::pauseLocked(std::unique_lock<std::mutex>& lock) {
    // Re-armed on every wakeup: another thread's run() may slip in between.
    while (snapshot_.state == State::Running) {
        pauseRequested_ = true;
        changed_.wait(lock);
    }
    pauseRequested_ = false;
}

void EmulatorSession::step() {
    std::lock_guard lock(mutex_);
    if (snapshot_.state == State::Paused) {
        applyTracing();
        Snapshot next = execute(1, snapshot_);
        if (next.state == State::Running) {
            next.state = State::Paused;
            next.status = file_->name() + ": paused";
            describePosition(next);
        }
        snapshot_ = std::move(next);
    }
}

void EmulatorSession::setTracing(bool enabled) {
    std::lock_guard lock(mutex_);
    tracing_ = enabled;
}

EmulatorSession::Snapshot EmulatorSession::snapshot() const {
    std::lock_guard lock(mutex_);
    return snapshot_;
}

void EmulatorSession::applyTracing() {
    if (tracing_ == traceInstalled_) {
        return;
    }
    traceInstalled_ = tracing_;
    process_->backend().setTraceHook(
        tracing_ ? cpu::TraceHook([](const cpu::CpuState&, const cpu::DecodedInst& inst) {
            log(LogChannel::Cpu, LogLevel::Debug, cpu::formatTraceLine(inst));
        })
                 : cpu::TraceHook());
}

void EmulatorSession::workerMain() {
    std::unique_lock lock(mutex_);
    for (;;) {
        changed_.wait(lock, [this] { return quit_ || snapshot_.state == State::Running; });
        if (quit_) {
            return;
        }
        while (snapshot_.state == State::Running && !pauseRequested_) {
            applyTracing();
            Snapshot current = snapshot_;
            lock.unlock();
            current = execute(kSlice, std::move(current));
            lock.lock();
            snapshot_ = std::move(current);
        }
        if (snapshot_.state == State::Running) {
            snapshot_.state = State::Paused;
            snapshot_.status = file_->name() + ": paused";
            describePosition(snapshot_);
        }
        pauseRequested_ = false;
        changed_.notify_all();
    }
}

// Leaves next.state Running if the guest can simply continue.
EmulatorSession::Snapshot EmulatorSession::execute(uint64_t maxInstructions, Snapshot next) {
    next.state = State::Running;
    const std::string name = process_->image().name;
    const auto finish = [&](LogLevel level, const std::string& what) {
        next.state = State::Finished;
        next.status = name + ": " + what;
        flushGuestOutput();
        log(LogChannel::Cpu, level, next.status);
    };
    try {
        const cpu::StopInfo stop = process_->runSlice(maxInstructions);
        next.instructions += stop.instructions;
        next.cpu = process_->state();
        next.exitCode = process_->exitCode();
        if (next.exitCode) {
            finish(LogLevel::Info, strf("exited with code %u (0x%x)", *next.exitCode,
                                        *next.exitCode));
        } else if (stop.reason == cpu::StopReason::Breakpoint) {
            next.state = State::Paused;
            next.status = name + strf(": breakpoint at 0x%" PRIx64, stop.rip);
        } else if (stop.reason != cpu::StopReason::InstructionLimit &&
                   stop.reason != cpu::StopReason::Blocked) {
            finish(LogLevel::Error, strf("%s at 0x%" PRIx64 " %s", cpu::toString(stop.reason),
                                         stop.rip, stop.detail.c_str()));
        }
    } catch (const std::exception& error) {
        // An unimplemented call, or an emulator failure such as running out of host memory.
        next.cpu = process_->state();
        finish(LogLevel::Error, error.what());
    }
    if (next.state != State::Running) {
        describePosition(next);
    }
    return next;
}

void EmulatorSession::describePosition(Snapshot& snapshot) const {
    if (const std::string import = process_->hle().describe(snapshot.cpu.rip); !import.empty()) {
        snapshot.nextInstruction = "HLE " + import;
        return;
    }
    try {
        cpu::DecodedInst inst;
        const bool decoded = cpu::decode(process_->memory(), snapshot.cpu.rip, inst) ==
                             cpu::DecodeStatus::Ok;
        snapshot.nextInstruction = decoded ? cpu::disassemble(inst) : "(cannot decode)";
    } catch (const GuestFault&) {
        snapshot.nextInstruction = "(not executable)";
    }
}

// The guest may write its console output in pieces; the log wants whole lines.
void EmulatorSession::guestOutput(std::string_view text) {
    for (const char c : text) {
        if (c == '\n') {
            flushGuestOutput();
        } else if (c != '\r') {
            partialLine_ += c;
        }
    }
}

void EmulatorSession::flushGuestOutput() {
    if (!partialLine_.empty()) {
        log(LogChannel::Guest, LogLevel::Info, partialLine_);
        partialLine_.clear();
    }
}

} // namespace macx::app
