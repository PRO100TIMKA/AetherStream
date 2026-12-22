#include "audio_wasapi.hpp"

#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmreg.h>
#include <wrl/client.h>
#include <opus.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace aether {

namespace {
constexpr int kTargetRate = 48000;
constexpr int kTargetChannels = 2;
constexpr int kFrameSamples = 480; // 10ms @ 48kHz
constexpr int kMaxOpusPacket = 1200;

bool IsFloatFormat(const WAVEFORMATEX* fmt) {
    // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT = {00000003-0000-0010-8000-00aa00389b71}
    static constexpr GUID kIeeeFloatSubtype = {
        0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 }
    };
    if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        return IsEqualGUID(ext->SubFormat, kIeeeFloatSubtype) != FALSE;
    }
    return false;
}
} // namespace

WasapiOpusCapturer::~WasapiOpusCapturer() {
    Stop();
}

void WasapiOpusCapturer::Start(AudioCallback cb, int bitrateBps) {
    Stop();
    on_audio_ = std::move(cb);
    running_.store(true);
    worker_ = std::thread(&WasapiOpusCapturer::CaptureLoop, this, bitrateBps);
}

void WasapiOpusCapturer::Stop() {
    running_.store(false);
    if (worker_.joinable()) {
        worker_.join();
    }
}

void WasapiOpusCapturer::CaptureLoop(int bitrateBps) {
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD taskIdx = 0;
    HANDLE mmTask = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);

    int opusErr = OPUS_OK;
    OpusEncoder* encoder = opus_encoder_create(kTargetRate, kTargetChannels, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &opusErr);
    if (!encoder || opusErr != OPUS_OK) {
        if (mmTask) AvRevertMmThreadCharacteristics(mmTask);
        if (SUCCEEDED(comHr)) CoUninitialize();
        return;
    }
    opus_encoder_ctl(encoder, OPUS_SET_BITRATE(bitrateBps));
    opus_encoder_ctl(encoder, OPUS_SET_COMPLEXITY(5));
    opus_encoder_ctl(encoder, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(encoder, OPUS_SET_PACKET_LOSS_PERC(5));

    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
    Microsoft::WRL::ComPtr<IMMDevice> device;
    Microsoft::WRL::ComPtr<IAudioClient> audioClient;
    Microsoft::WRL::ComPtr<IAudioCaptureClient> captureClient;
    WAVEFORMATEX* mixFmt = nullptr;

    bool initOk = SUCCEEDED(CoCreateInstance(
        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)));
    if (initOk) initOk = SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device));
    if (initOk) initOk = SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                                    reinterpret_cast<void**>(audioClient.GetAddressOf())));
    if (initOk) initOk = SUCCEEDED(audioClient->GetMixFormat(&mixFmt)) && mixFmt != nullptr;
    if (initOk) {
        REFERENCE_TIME bufDur = 400'000; // 40ms
        initOk = SUCCEEDED(audioClient->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_LOOPBACK,
            bufDur, 0, mixFmt, nullptr));
    }
    if (initOk) initOk = SUCCEEDED(audioClient->GetService(IID_PPV_ARGS(&captureClient)));
    if (initOk) initOk = SUCCEEDED(audioClient->Start());

    if (initOk) {
        const bool isFloat = IsFloatFormat(mixFmt);
        const uint32_t srcRate = mixFmt->nSamplesPerSec;
        const uint32_t srcCh = mixFmt->nChannels;
        const double resampleStep = static_cast<double>(srcRate) / static_cast<double>(kTargetRate);
        double resamplePos = 0.0;

        std::vector<float> pendingStereo;
        pendingStereo.reserve(kFrameSamples * 4 * kTargetChannels);
        std::vector<float> resampledChunk;
        uint8_t opusBuf[kMaxOpusPacket];

        while (running_.load()) {
            UINT32 nextPacketFrames = 0;
            if (FAILED(captureClient->GetNextPacketSize(&nextPacketFrames))) break;

            if (nextPacketFrames == 0) {
                Sleep(2);
                continue;
            }

            while (nextPacketFrames > 0 && running_.load()) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (FAILED(captureClient->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;

                resampledChunk.resize(static_cast<size_t>(frames) * kTargetChannels);
                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !data) {
                    std::fill(resampledChunk.begin(), resampledChunk.end(), 0.0f);
                } else if (isFloat && mixFmt->wBitsPerSample == 32) {
                    const float* f = reinterpret_cast<const float*>(data);
                    for (UINT32 i = 0; i < frames; ++i) {
                        float l = f[i * srcCh];
                        float r = (srcCh > 1) ? f[i * srcCh + 1] : l;
                        resampledChunk[i * 2 + 0] = std::clamp(l, -1.0f, 1.0f);
                        resampledChunk[i * 2 + 1] = std::clamp(r, -1.0f, 1.0f);
                    }
                } else if (mixFmt->wBitsPerSample == 16) {
                    const int16_t* s = reinterpret_cast<const int16_t*>(data);
                    constexpr float inv = 1.0f / 32768.0f;
                    for (UINT32 i = 0; i < frames; ++i) {
                        float l = s[i * srcCh] * inv;
                        float r = (srcCh > 1) ? s[i * srcCh + 1] * inv : l;
                        resampledChunk[i * 2 + 0] = l;
                        resampledChunk[i * 2 + 1] = r;
                    }
                } else {
                    std::fill(resampledChunk.begin(), resampledChunk.end(), 0.0f);
                }

                captureClient->ReleaseBuffer(frames);

                if (srcRate == kTargetRate) {
                    pendingStereo.insert(pendingStereo.end(), resampledChunk.begin(), resampledChunk.end());
                } else {
                    // Linear resample to 48kHz stereo
                    while (resamplePos < static_cast<double>(frames)) {
                        size_t idx0 = static_cast<size_t>(resamplePos);
                        size_t idx1 = std::min<size_t>(idx0 + 1, frames - 1);
                        float frac = static_cast<float>(resamplePos - static_cast<double>(idx0));
                        float l = resampledChunk[idx0 * 2] * (1.0f - frac) + resampledChunk[idx1 * 2] * frac;
                        float r = resampledChunk[idx0 * 2 + 1] * (1.0f - frac) + resampledChunk[idx1 * 2 + 1] * frac;
                        pendingStereo.push_back(l);
                        pendingStereo.push_back(r);
                        resamplePos += resampleStep;
                    }
                    resamplePos -= static_cast<double>(frames);
                    if (resamplePos < 0.0) resamplePos = 0.0;
                }

                constexpr size_t frameFloats = kFrameSamples * kTargetChannels;
                while (pendingStereo.size() >= frameFloats && running_.load()) {
                    int bytes = opus_encode_float(encoder, pendingStereo.data(), kFrameSamples, opusBuf, kMaxOpusPacket);
                    if (bytes > 0 && on_audio_) {
                        on_audio_(opusBuf, static_cast<size_t>(bytes), static_cast<uint32_t>(GetTickCount64()));
                    }
                    pendingStereo.erase(pendingStereo.begin(), pendingStereo.begin() + static_cast<std::ptrdiff_t>(frameFloats));
                }

                if (FAILED(captureClient->GetNextPacketSize(&nextPacketFrames))) break;
            }
        }
        audioClient->Stop();
    }

    if (mixFmt) CoTaskMemFree(mixFmt);
    opus_encoder_destroy(encoder);
    if (mmTask) AvRevertMmThreadCharacteristics(mmTask);
    if (SUCCEEDED(comHr)) CoUninitialize();
}

} // namespace aether
