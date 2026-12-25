#include "app/session/emulator_session.hpp"
#include "app/session/log_buffer.hpp"
#include "tests/check.hpp"
#include "tests/image_builder.hpp"

#include <chrono>
#include <thread>

using namespace macx;
using namespace macx::app;
using namespace macx::test;
using State = EmulatorSession::State;

namespace {

os::PeFile image(ImageBuilder builder) {
    return os::PeFile::parse(builder.build(), "test.exe");
}

ImageBuilder codeImage(std::initializer_list<uint8_t> code) {
    ImageBuilder b;
    b.imports = {"ExitProcess"};
    b.emit(code);
    return b;
}

template <typename Predicate>
bool eventually(Predicate predicate) {
    for (int i = 0; i < 2000; ++i) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

bool reaches(const EmulatorSession& session, State state) {
    return eventually([&] { return session.snapshot().state == state; });
}

} // namespace

int main() {
    LogBuffer buffer(1000);
    setLogSink([&](LogChannel c, LogLevel l, std::string_view t) { buffer.append(c, l, t); });
    const auto logged = [&](LogChannel channel, const std::string& text) {
        bool found = false;
        for (const LogEntry& entry : buffer.drain()) {
            found = found || (entry.channel == channel &&
                              entry.text.find(text) != std::string::npos);
        }
        return found;
    };

    {
        EmulatorSession session;
        CHECK(session.snapshot().state == State::Empty);
        session.run(); // All no-ops with nothing loaded.
        session.step();
        session.pause();
        session.reset();
        CHECK(session.snapshot().state == State::Empty);

        // Step, then run to the exit.
        session.load(image(helloImage()));
        CHECK(session.snapshot().state == State::Paused);
        CHECK(session.snapshot().nextInstruction == "sub rsp, 0x38");
        session.step();
        session.step();
        CHECK(session.snapshot().instructions == 2);
        session.step(); // Now at the import.
        CHECK(session.snapshot().nextInstruction == "HLE KERNEL32.dll!GetStdHandle");
        session.run();
        CHECK(reaches(session, State::Finished));
        CHECK(session.snapshot().exitCode == 42u);
        CHECK(logged(LogChannel::Guest, "hi!"));
        session.run(); // Finished: does nothing.
        CHECK(session.snapshot().state == State::Finished);

        session.reset();
        CHECK(session.snapshot().state == State::Paused && !session.snapshot().exitCode);
        session.setTracing(true);
        session.step();
        CHECK(logged(LogChannel::Cpu, "sub rsp, 0x38"));
        session.run();
        CHECK(reaches(session, State::Finished));
        CHECK(logged(LogChannel::Cpu, "mov ecx, 0xfffffff5"));
        session.setTracing(false);

        // A failed load keeps the previous program.
        CHECK_THROWS(session.load("/nonexistent.exe"), std::runtime_error);
        CHECK(session.snapshot().state == State::Finished);

        // inc rax; jmp back: pause stops it, and it resumes where it was.
        session.load(image(codeImage({0x48, 0xFF, 0xC0, 0xEB, 0xFB})));
        session.run();
        CHECK(eventually([&] { return session.snapshot().instructions > 0; }));
        session.pause();
        const auto paused = session.snapshot();
        CHECK(paused.state == State::Paused && paused.cpu.gpr[cpu::RAX] > 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(session.snapshot().instructions == paused.instructions);
        session.step();
        CHECK(session.snapshot().instructions == paused.instructions + 1);

        // Controls from several threads at once.
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&session, t] {
                for (int i = 0; i < 50; ++i) {
                    switch ((i + t) % 4) {
                    case 0: session.run(); break;
                    case 1: session.pause(); break;
                    case 2: session.step(); break;
                    default: session.reset(); break;
                    }
                    (void)session.snapshot();
                }
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
        session.pause();
        CHECK(session.snapshot().state == State::Paused);

        // Breakpoints pause and can be continued; faults finish.
        session.load(image(codeImage({0xCC, 0x0F, 0x0B})));
        session.run();
        CHECK(reaches(session, State::Paused));
        CHECK(session.snapshot().status.find("breakpoint") != std::string::npos);
        session.run();
        CHECK(reaches(session, State::Finished));
        CHECK(session.snapshot().status.find("invalid opcode") != std::string::npos);

        // A guest that waits can be paused, stepped and continued. Event 0x100 is the first handle.
        ImageBuilder waiting;
        waiting.imports = {"CreateEventA", "WaitForSingleObject", "ExitProcess"};
        waiting.emit({0x48, 0x83, 0xEC, 0x28, 0x31, 0xC9, 0x31, 0xD2, 0x45, 0x31, 0xC0, 0x45, 0x31,
                      0xC9}); // sub rsp, 0x28; four null arguments
        waiting.callImport(0);
        waiting.emit({0x48, 0x89, 0xC1, 0xBA, 0x60, 0xEA, 0x00, 0x00}); // One minute
        waiting.callImport(1);
        waiting.emit({0x89, 0xC1});
        waiting.callImport(2);
        os::GuestProcess* process = nullptr;
        EmulatorSession waiter([&](os::GuestProcess& p) { process = &p; });
        waiter.load(image(waiting));
        waiter.run();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        waiter.pause();
        CHECK(waiter.snapshot().state == State::Paused);
        CHECK(waiter.snapshot().nextInstruction == "HLE KERNEL32.dll!WaitForSingleObject");
        const uint64_t before = waiter.snapshot().instructions;
        waiter.step();
        CHECK(waiter.snapshot().instructions == before);
        CHECK(waiter.snapshot().nextInstruction == "HLE KERNEL32.dll!WaitForSingleObject");
        const auto event = process->events().find(waiter.snapshot().cpu.gpr[cpu::RCX]);
        CHECK(event != nullptr);
        waiter.run();
        if (event) {
            event->set();
        }
        CHECK(reaches(waiter, State::Finished) && waiter.snapshot().exitCode == 0u);

        // Unimplemented imports are reported, not fatal to the host.
        ImageBuilder unknown;
        unknown.imports = {"CreateFiberEx"};
        unknown.callImport(0);
        session.load(image(unknown));
        session.run();
        CHECK(reaches(session, State::Finished));
        CHECK(session.snapshot().status.find("CreateFiberEx") != std::string::npos);

        session.load(image(codeImage({0xEB, 0xFE})));
        session.run();
    } // Destroyed while running.

    LogBuffer small(2);
    for (const char* text : {"a", "b", "c"}) {
        small.append(LogChannel::Cpu, LogLevel::Info, text);
    }
    const auto entries = small.drain();
    CHECK(entries.size() == 2 && entries[0].text == "b" && entries[0].sequence == 1);
    CHECK(small.drain().empty());
    setLogSink({});
    return testResult();
}
