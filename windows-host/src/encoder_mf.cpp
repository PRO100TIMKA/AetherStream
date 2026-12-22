#include "encoder_mf.hpp"
#include "config.hpp"

#include <codecapi.h>
#include <mferror.h>
#include <oleauto.h>
#include <propvarutil.h>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace aether {

namespace {
bool AnnexBContainsIdr(const uint8_t* data, size_t len, uint8_t codec) {
    size_t i = 0;
    while (i + 4 < len) {
        size_t scLen = 0;
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) scLen = 3;
        else if (i + 4 < len && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) scLen = 4;
        if (scLen == 0) {
            ++i;
            continue;
        }
        uint8_t nal = data[i + scLen];
        if (codec == 1) {
            uint8_t type = nal & 0x1F;
            if (type == 5) return true; // H.264 IDR
        } else {
            uint8_t type = (nal >> 1) & 0x3F;
            if (type >= 16 && type <= 21) return true; // HEVC BLA/IDR/CRA
        }
        i += scLen + 1;
    }
    return false;
}
} // namespace

MediaFoundationEncoder::~MediaFoundationEncoder() {
    Shutdown();
}

void MediaFoundationEncoder::Shutdown() {
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    }
    codec_api_.Reset();
    event_gen_.Reset();
    mft_.Reset();
    vp_out_view_.Reset();
    cached_in_view_.Reset();
    cached_in_tex_ = nullptr;
    nv12_staging_.Reset();
    nv12_tex_.Reset();
    vp_.Reset();
    vp_enum_.Reset();
    video_context_.Reset();
    video_device_.Reset();
    dxgi_manager_.Reset();
    if (mf_started_) {
        MFShutdown();
        mf_started_ = false;
    }
    device_ = nullptr;
    context_ = nullptr;
    is_async_ = false;
    is_hardware_ = false;
    use_dxgi_buffers_ = false;
    intra_refresh_active_ = false;
    need_input_ready_ = false;
    frame_index_ = 0;
    last_encode_us_.store(0);
}

bool MediaFoundationEncoder::Initialize(ID3D11Device* device, ID3D11DeviceContext* context, const EncoderConfig& cfg) {
    Shutdown();
    if (!device || !context || cfg.width < 2 || cfg.height < 2) return false;

    device_ = device;
    context_ = context;
    width_ = cfg.width & ~1u;
    height_ = cfg.height & ~1u;
    fps_ = std::clamp<uint32_t>(cfg.fps, 15, 120);
    current_bitrate_kbps_.store(std::clamp<uint32_t>(cfg.bitrate_kbps, 1000, 100000));
    force_keyframe_.store(true);

    if (FAILED(MFStartup(MF_VERSION))) return false;
    mf_started_ = true;

    if (FAILED(MFCreateDXGIDeviceManager(&reset_token_, &dxgi_manager_))) return false;
    if (FAILED(dxgi_manager_->ResetDevice(device_, reset_token_))) return false;

    if (!InitVideoProcessor()) return false;

    bool ok = CreateMft(cfg.codec);
    if (!ok && cfg.codec != 1) {
        ok = CreateMft(1); // Fallback HEVC -> H.264
    }
    if (!ok) {
        Shutdown();
        return false;
    }

    mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return true;
}

bool MediaFoundationEncoder::InitVideoProcessor() {
    if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&video_device_)))) return false;
    if (FAILED(context_->QueryInterface(IID_PPV_ARGS(&video_context_)))) return false;

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputWidth = width_;
    cd.InputHeight = height_;
    cd.OutputWidth = width_;
    cd.OutputHeight = height_;
    cd.InputFrameRate.Numerator = fps_;
    cd.InputFrameRate.Denominator = 1;
    cd.OutputFrameRate.Numerator = fps_;
    cd.OutputFrameRate.Denominator = 1;
    cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;

    if (FAILED(video_device_->CreateVideoProcessorEnumerator(&cd, &vp_enum_))) return false;
    if (FAILED(video_device_->CreateVideoProcessor(vp_enum_.Get(), 0, &vp_))) return false;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width_;
    td.Height = height_;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &nv12_tex_))) return false;

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ovd.Texture2D.MipSlice = 0;
    if (FAILED(video_device_->CreateVideoProcessorOutputView(nv12_tex_.Get(), vp_enum_.Get(), &ovd, &vp_out_view_))) {
        return false;
    }

    // No staging texture allocated here: hardware zero-copy path stays 100% in VRAM.
    return true;
}

bool MediaFoundationEncoder::CreateMft(uint8_t desiredCodec) {
    GUID subtype = (desiredCodec == 2) ? MFVideoFormat_HEVC : MFVideoFormat_H264;
    MFT_REGISTER_TYPE_INFO outInfo{ MFMediaType_Video, subtype };

    UINT32 flagSets[2] = {
        MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
        MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER
    };

    for (int pass = 0; pass < 2; ++pass) {
        if (pass == 1 && desiredCodec == 2) break; // Prefer hardware for HEVC
        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        HRESULT hr = MFTEnumEx(
            MFT_CATEGORY_VIDEO_ENCODER,
            flagSets[pass],
            nullptr,
            &outInfo,
            &activates,
            &count);
        if (FAILED(hr) || count == 0) continue;

        for (UINT32 i = 0; i < count; ++i) {
            Microsoft::WRL::ComPtr<IMFTransform> candidate;
            if (FAILED(activates[i]->ActivateObject(IID_PPV_ARGS(&candidate)))) {
                continue;
            }

            // Capture friendly encoder name
            LPWSTR nameBuf = nullptr;
            UINT32 nameLen = 0;
            std::string foundName = (pass == 0) ? "Hardware Encoder" : "MS Software H.264";
            if (SUCCEEDED(activates[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &nameBuf, &nameLen)) && nameBuf) {
                foundName = WideToUtf8(std::wstring(nameBuf, nameLen));
                CoTaskMemFree(nameBuf);
            }

            mft_ = candidate;
            is_hardware_ = (pass == 0);
            active_codec_ = desiredCodec;
            encoder_name_ = foundName;
            use_dxgi_buffers_ = false;
            is_async_ = false;
            event_gen_.Reset();
            codec_api_.Reset();

            // Unlock async hardware MFT & force pipeline-level zero-reorder low latency
            Microsoft::WRL::ComPtr<IMFAttributes> attrs;
            if (SUCCEEDED(mft_->GetAttributes(&attrs)) && attrs) {
                attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
                UINT32 isAsync = 0;
                if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync)) && isAsync) {
                    attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                    if (SUCCEEDED(mft_.As(&event_gen_))) {
                        is_async_ = true;
                    }
                }
            }

            if (is_hardware_ && dxgi_manager_) {
                if (SUCCEEDED(mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                                   reinterpret_cast<ULONG_PTR>(dxgi_manager_.Get())))) {
                    use_dxgi_buffers_ = true;
                }
            }

            // Apply CodecAPI both before and after media types (some NVENC/AMF/QSV MFTs reset on SetOutputType)
            ConfigureCodecApi();
            if (ConfigureMftTypes()) {
                ConfigureCodecApi();
                for (UINT32 j = 0; j < count; ++j) activates[j]->Release();
                CoTaskMemFree(activates);
                return true;
            }

            mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
            codec_api_.Reset();
            event_gen_.Reset();
            mft_.Reset();
        }

        for (UINT32 j = 0; j < count; ++j) activates[j]->Release();
        CoTaskMemFree(activates);
    }
    return false;
}

bool MediaFoundationEncoder::ConfigureCodecApi() {
    if (FAILED(mft_.As(&codec_api_)) || !codec_api_) return false;

    VARIANT v;
    VariantInit(&v);

    // 1. Ultra-low-latency & zero reorder delay (disables lookahead / reordering buffers)
    v.vt = VT_BOOL;
    v.boolVal = VARIANT_TRUE;
    codec_api_->SetValue(&CODECAPI_AVLowLatencyMode, &v);
    codec_api_->SetValue(&CODECAPI_AVEncCommonLowLatency, &v);
    codec_api_->SetValue(&CODECAPI_AVEncCommonRealTime, &v);

    // 2. Zero B-frames & minimal single reference frame (fastest decode, zero lookahead)
    v.vt = VT_UI4;
    v.ulVal = 0;
    codec_api_->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v);

    v.ulVal = 1;
    codec_api_->SetValue(&CODECAPI_AVEncVideoMaxNumRefFrame, &v);

    // 3. Disable adaptive rate/AQ lookahead modes
    v.ulVal = eAVEncAdaptiveMode_None;
    codec_api_->SetValue(&CODECAPI_AVEncAdaptiveMode, &v);

    // 4. Strict CBR preferred on hardware encoders for steady Wi-Fi pacing without IDR spikes
    v.ulVal = eAVEncCommonRateControlMode_CBR;
    if (FAILED(codec_api_->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v))) {
        v.ulVal = eAVEncCommonRateControlMode_LowDelayVBR;
        codec_api_->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);
    }

    uint32_t bps = current_bitrate_kbps_.load() * 1000u;
    // Allow 2x single-frame VBV headroom so NVENC finishes in 1 fast pass (~2-3ms) without multi-pass stalls
    uint32_t vbvBytes = std::max<uint32_t>(32768u, (bps / std::max<uint32_t>(1u, 8u * fps_)) * 2u);

    v.ulVal = bps;
    codec_api_->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);

    v.ulVal = static_cast<ULONG>(bps * 1.15);
    codec_api_->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v);

    v.ulVal = vbvBytes;
    codec_api_->SetValue(&CODECAPI_AVEncCommonBufferSize, &v);

    // 5. Long GOP (recovery via FEC + throttled IDR) + fastest encoding speed preset (0)
    v.ulVal = fps_ * 5;
    codec_api_->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);

    v.ulVal = 0; // Ultra-low-latency speed bias (0 = fastest)
    codec_api_->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &v);

    // 6. Skip Gradual Intra Refresh on NVIDIA NVENC MFT (adds per-frame intra work & latency on Turing);
    // rely on clean P-frames + XOR FEC + cooldown-gated IDR instead.
    bool isNvidia = (encoder_name_.find("NVIDIA") != std::string::npos) ||
                    (encoder_name_.find("NVENC") != std::string::npos);
    if (!isNvidia) {
        v.vt = VT_UI4;
        v.ulVal = 1;
        intra_refresh_active_ = SUCCEEDED(codec_api_->SetValue(&CODECAPI_AVEncVideoGradualIntraRefresh, &v));
        if (!intra_refresh_active_) {
            v.vt = VT_BOOL;
            v.boolVal = VARIANT_TRUE;
            intra_refresh_active_ = SUCCEEDED(codec_api_->SetValue(&CODECAPI_AVEncVideoGradualIntraRefresh, &v));
        }
    } else {
        intra_refresh_active_ = false;
    }

    return true;
}

bool MediaFoundationEncoder::ConfigureMftTypes() {
    GUID outSubtype = (active_codec_ == 2) ? MFVideoFormat_HEVC : MFVideoFormat_H264;
    Microsoft::WRL::ComPtr<IMFMediaType> outType;
    if (FAILED(MFCreateMediaType(&outType))) return false;
    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outType->SetGUID(MF_MT_SUBTYPE, outSubtype);
    outType->SetUINT32(MF_MT_AVG_BITRATE, current_bitrate_kbps_.load() * 1000u);
    outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, width_, height_);
    MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, fps_, 1);
    MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    if (active_codec_ == 1) {
        outType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
    }

    if (FAILED(mft_->SetOutputType(0, outType.Get(), 0))) return false;

    Microsoft::WRL::ComPtr<IMFMediaType> inType;
    if (FAILED(MFCreateMediaType(&inType))) return false;
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, width_, height_);
    MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, fps_, 1);
    MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    if (FAILED(mft_->SetInputType(0, inType.Get(), 0))) return false;
    return true;
}

void MediaFoundationEncoder::SetBitrateKbps(uint32_t kbps) {
    kbps = std::clamp<uint32_t>(kbps, 1000, 100000);
    current_bitrate_kbps_.store(kbps);
    if (!codec_api_) return;
    VARIANT v;
    VariantInit(&v);
    uint32_t bps = kbps * 1000u;
    uint32_t vbvBytes = std::max<uint32_t>(32768u, (bps / std::max<uint32_t>(1u, 8u * fps_)) * 2u);
    v.vt = VT_UI4;
    v.ulVal = bps;
    codec_api_->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
    v.ulVal = static_cast<ULONG>(bps * 1.15);
    codec_api_->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v);
    v.ulVal = vbvBytes;
    codec_api_->SetValue(&CODECAPI_AVEncCommonBufferSize, &v);
}

void MediaFoundationEncoder::RequestKeyFrame() {
    force_keyframe_.store(true);
}

bool MediaFoundationEncoder::ConvertBgraToNv12(ID3D11Texture2D* bgraTex) {
    // Reuse cached VideoProcessorInputView when DxgiCapturer passes the same work_tex_ (zero per-frame view creation)
    if (bgraTex != cached_in_tex_ || !cached_in_view_) {
        cached_in_view_.Reset();
        cached_in_tex_ = bgraTex;
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.FourCC = 0;
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.MipSlice = 0;
        if (FAILED(video_device_->CreateVideoProcessorInputView(bgraTex, vp_enum_.Get(), &ivd, &cached_in_view_))) {
            cached_in_tex_ = nullptr;
            return false;
        }
    }

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = cached_in_view_.Get();

    RECT rc{ 0, 0, static_cast<LONG>(width_), static_cast<LONG>(height_) };
    video_context_->VideoProcessorSetStreamSourceRect(vp_.Get(), 0, TRUE, &rc);
    video_context_->VideoProcessorSetStreamDestRect(vp_.Get(), 0, TRUE, &rc);
    video_context_->VideoProcessorSetOutputTargetRect(vp_.Get(), TRUE, &rc);

    HRESULT hr = video_context_->VideoProcessorBlt(vp_.Get(), vp_out_view_.Get(), 0, 1, &stream);
    return SUCCEEDED(hr);
}

bool MediaFoundationEncoder::BuildInputSample(uint64_t timestampMs, Microsoft::WRL::ComPtr<IMFSample>& outSample) {
    if (FAILED(MFCreateSample(&outSample))) return false;
    Microsoft::WRL::ComPtr<IMFMediaBuffer> buf;

    if (use_dxgi_buffers_) {
        // Strict VRAM-to-VRAM Zero-Copy path: pass ID3D11Texture2D directly into hardware MFT
        if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12_tex_.Get(), 0, FALSE, &buf))) {
            return false;
        }
    } else {
        // Software MFT fallback only (never allocated when hardware encoder accepts DXGI surfaces)
        if (!nv12_staging_) {
            D3D11_TEXTURE2D_DESC st{};
            st.Width = width_;
            st.Height = height_;
            st.MipLevels = 1;
            st.ArraySize = 1;
            st.Format = DXGI_FORMAT_NV12;
            st.SampleDesc.Count = 1;
            st.Usage = D3D11_USAGE_STAGING;
            st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(device_->CreateTexture2D(&st, nullptr, &nv12_staging_))) return false;
        }
        context_->CopyResource(nv12_staging_.Get(), nv12_tex_.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(nv12_staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;

        DWORD ySize = width_ * height_;
        DWORD totalSize = ySize + ySize / 2;
        if (FAILED(MFCreateMemoryBuffer(totalSize, &buf))) {
            context_->Unmap(nv12_staging_.Get(), 0);
            return false;
        }
        BYTE* dst = nullptr;
        if (SUCCEEDED(buf->Lock(&dst, nullptr, nullptr))) {
            const uint8_t* srcY = static_cast<const uint8_t*>(mapped.pData);
            for (uint32_t y = 0; y < height_; ++y) {
                std::memcpy(dst + y * width_, srcY + y * mapped.RowPitch, width_);
            }
            const uint8_t* srcUV = srcY + static_cast<size_t>(mapped.RowPitch) * height_;
            uint8_t* dstUV = dst + ySize;
            for (uint32_t y = 0; y < height_ / 2; ++y) {
                std::memcpy(dstUV + y * width_, srcUV + y * mapped.RowPitch, width_);
            }
            buf->Unlock();
            buf->SetCurrentLength(totalSize);
        }
        context_->Unmap(nv12_staging_.Get(), 0);
    }

    outSample->AddBuffer(buf.Get());
    LONGLONG dur = 10'000'000LL / static_cast<LONGLONG>(fps_);
    outSample->SetSampleTime(static_cast<LONGLONG>(frame_index_++) * dur);
    outSample->SetSampleDuration(dur);
    (void)timestampMs;
    return true;
}

void MediaFoundationEncoder::ExtractSampleBytes(IMFSample* sample, uint64_t timestampMs, uint32_t encodeUs, std::vector<EncodedPacket>& outPackets) {
    if (!sample) return;
    Microsoft::WRL::ComPtr<IMFMediaBuffer> buf;
    if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) return;

    BYTE* data = nullptr;
    DWORD len = 0;
    if (FAILED(buf->Lock(&data, nullptr, &len)) || !data || len == 0) return;

    UINT32 cleanPoint = 0;
    bool isKey = false;
    if (SUCCEEDED(sample->GetUINT32(MFSampleExtension_CleanPoint, &cleanPoint)) && cleanPoint != 0) {
        isKey = true;
    } else {
        isKey = AnnexBContainsIdr(data, len, active_codec_);
    }

    EncodedPacket pkt;
    pkt.data.assign(data, data + len);
    pkt.is_keyframe = isKey;
    pkt.intra_refresh = intra_refresh_active_;
    pkt.codec = active_codec_;
    pkt.timestamp_ms = timestampMs;
    pkt.encode_us = encodeUs;
    outPackets.push_back(std::move(pkt));

    buf->Unlock();
}

void MediaFoundationEncoder::DrainOutputSync(uint64_t timestampMs, uint32_t encodeUs, std::vector<EncodedPacket>& outPackets) {
    MFT_OUTPUT_STREAM_INFO info{};
    if (FAILED(mft_->GetOutputStreamInfo(0, &info))) return;
    bool mftProvidesSamples = (info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;

    while (true) {
        MFT_OUTPUT_DATA_BUFFER outBuf{};
        Microsoft::WRL::ComPtr<IMFSample> sample;
        if (!mftProvidesSamples) {
            if (FAILED(MFCreateSample(&sample))) break;
            Microsoft::WRL::ComPtr<IMFMediaBuffer> buf;
            DWORD sz = std::max<DWORD>(info.cbSize, 256 * 1024);
            if (FAILED(MFCreateMemoryBuffer(sz, &buf))) break;
            sample->AddBuffer(buf.Get());
            outBuf.pSample = sample.Get();
        }

        DWORD status = 0;
        HRESULT hr = mft_->ProcessOutput(0, 1, &outBuf, &status);
        if (outBuf.pEvents) outBuf.pEvents->Release();

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (mftProvidesSamples && outBuf.pSample) outBuf.pSample->Release();
            break;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (mftProvidesSamples && outBuf.pSample) outBuf.pSample->Release();
            Microsoft::WRL::ComPtr<IMFMediaType> newType;
            if (SUCCEEDED(mft_->GetOutputAvailableType(0, 0, &newType))) {
                mft_->SetOutputType(0, newType.Get(), 0);
            }
            continue;
        }
        if (FAILED(hr)) {
            if (mftProvidesSamples && outBuf.pSample) outBuf.pSample->Release();
            break;
        }

        if (outBuf.pSample) {
            ExtractSampleBytes(outBuf.pSample, timestampMs, encodeUs, outPackets);
            if (mftProvidesSamples) outBuf.pSample->Release();
        }
    }
}

bool MediaFoundationEncoder::EncodeFrame(ID3D11Texture2D* bgraTex, uint64_t timestampMs, std::vector<EncodedPacket>& outPackets) {
    outPackets.clear();
    if (!mft_ || !bgraTex) return false;
    auto encStart = std::chrono::steady_clock::now();

    if (!ConvertBgraToNv12(bgraTex)) return false;

    if (force_keyframe_.exchange(false) && codec_api_) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_UI4;
        v.ulVal = 1;
        codec_api_->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
    }

    Microsoft::WRL::ComPtr<IMFSample> inSample;
    if (!BuildInputSample(timestampMs, inSample)) return false;

    auto elapsedUs = [&]() -> uint32_t {
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - encStart).count();
        uint32_t u = static_cast<uint32_t>(std::clamp<long long>(us, 0, 655000));
        last_encode_us_.store(u, std::memory_order_relaxed);
        return u;
    };

    if (!is_async_) {
        HRESULT hr = mft_->ProcessInput(0, inSample.Get(), 0);
        if (hr == MF_E_NOTACCEPTING) {
            DrainOutputSync(timestampMs, elapsedUs(), outPackets);
            hr = mft_->ProcessInput(0, inSample.Get(), 0);
        }
        if (FAILED(hr)) return false;
        DrainOutputSync(timestampMs, elapsedUs(), outPackets);
        uint32_t totalUs = elapsedUs();
        for (auto& pkt : outPackets) pkt.encode_us = totalUs;
        return true;
    }

    // Async hardware MFT event loop (NVENC / AMF / Intel QSV)
    bool inputSubmitted = false;
    for (int iter = 0; iter < 16; ++iter) {
        if (need_input_ready_ && !inputSubmitted) {
            need_input_ready_ = false;
            if (SUCCEEDED(mft_->ProcessInput(0, inSample.Get(), 0))) {
                inputSubmitted = true;
            }
        }

        Microsoft::WRL::ComPtr<IMFMediaEvent> ev;
        DWORD getFlags = (inputSubmitted && !outPackets.empty()) ? MF_EVENT_FLAG_NO_WAIT : 0;
        HRESULT hr = event_gen_->GetEvent(getFlags, &ev);
        if (hr == MF_E_NO_EVENTS_AVAILABLE) break;
        if (FAILED(hr) || !ev) break;

        MediaEventType evType = MEUnknown;
        ev->GetType(&evType);

        if (evType == METransformNeedInput) {
            if (!inputSubmitted) {
                if (SUCCEEDED(mft_->ProcessInput(0, inSample.Get(), 0))) {
                    inputSubmitted = true;
                }
            } else {
                need_input_ready_ = true;
                break;
            }
        } else if (evType == METransformHaveOutput) {
            DrainOutputSync(timestampMs, elapsedUs(), outPackets);
            if (inputSubmitted && !outPackets.empty()) {
                uint32_t totalUs = elapsedUs();
                for (auto& pkt : outPackets) pkt.encode_us = totalUs;
                break;
            }
        } else if (evType == METransformDrainComplete) {
            break;
        }
    }
    return inputSubmitted;
}

} // namespace aether
