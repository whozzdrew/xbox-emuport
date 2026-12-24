// Plays half a second of a 440 Hz triangle wave and waits for it to finish. Exits with 0 on success
// and 3 if there is no audio device.
#define INITGUID
#include "sample.hpp"

#include <xaudio2.h>

extern "C" void start() {
    constexpr UINT32 kRate = 44000; // 100 samples per period
    constexpr UINT32 kPeriod = 100;
    constexpr UINT32 kPeriods = 220;

    IXAudio2* xaudio = nullptr;
    check(XAudio2Create(&xaudio, 0, XAUDIO2_DEFAULT_PROCESSOR), "XAudio2Create");
    IXAudio2MasteringVoice* master = nullptr;
    const HRESULT opened = xaudio->CreateMasteringVoice(&master);
    if (opened == static_cast<HRESULT>(0x88960004)) { // XAUDIO2_E_DEVICE_INVALIDATED
        print("no audio device\r\n");
        ExitProcess(3);
    }
    check(opened, "CreateMasteringVoice");

    WAVEFORMATEX format = {};
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = 1;
    format.nSamplesPerSec = kRate;
    format.wBitsPerSample = 16;
    format.nBlockAlign = 2;
    format.nAvgBytesPerSec = kRate * 2;
    IXAudio2SourceVoice* voice = nullptr;
    check(xaudio->CreateSourceVoice(&voice, &format), "CreateSourceVoice");

    static SHORT wave[kPeriod];
    for (int i = 0; i < static_cast<int>(kPeriod); ++i) {
        const int ramp = i < 50 ? i - 25 : 75 - i; // -25 to 25 and back
        wave[i] = static_cast<SHORT>(ramp * 200);
    }
    XAUDIO2_BUFFER buffer = {};
    buffer.Flags = XAUDIO2_END_OF_STREAM;
    buffer.AudioBytes = sizeof(wave);
    buffer.pAudioData = reinterpret_cast<const BYTE*>(wave);
    buffer.LoopCount = kPeriods - 1;
    check(voice->SubmitSourceBuffer(&buffer), "SubmitSourceBuffer");
    check(voice->SetVolume(0.5f), "SetVolume");
    check(voice->Start(), "Start");

    XAUDIO2_VOICE_STATE state = {};
    do {
        voice->GetState(&state);
    } while (state.BuffersQueued != 0);

    voice->DestroyVoice();
    master->DestroyVoice();
    xaudio->Release();
    print("played 22000 samples\r\n");
    ExitProcess(0);
}
