#pragma once

#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>
#include <icodecapi.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace aether {

struct EncodedPacket {
    std::vector<uint8_t> data; // Annex-B H.264 / HEVC byte stream
    bool is_keyframe = false;
    bool intra_refresh = false;
    uint8_t codec = 1;         // 1 = H.264, 2 = HEVC
    uint64_t timestamp_ms = 0;
    uint32_t encode_us = 0;
};

struct EncoderConfig {
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
    uint32_t bitrate_kbps = 15000;
    uint8_t codec = 1; // 1 = H.264, 2 = HEVC
};

class MediaFoundationEncoder {
public:
    MediaFoundationEncoder() = default;
    ~MediaFoundationEncoder();

    bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context, const EncoderConfig& cfg);
    void Shutdown();

    bool EncodeFrame(ID3D11Texture2D* bgraTex, uint64_t timestampMs, std::vector<EncodedPacket>& outPackets);

    void SetBitrateKbps(uint32_t kbps);
    void RequestKeyFrame();

    uint8_t ActiveCodec() const { return active_codec_; }
    bool IsHardware() const { return is_hardware_; }
    bool IntraRefreshActive() const { return intra_refresh_active_; }
    const std::string& EncoderName() const { return encoder_name_; }
    uint32_t CurrentBitrateKbps() const { return current_bitrate_kbps_.load(); }
    uint32_t LastEncodeUs() const { return last_encode_us_.load(); }

private:
    bool InitVideoProcessor();
    bool CreateMft(uint8_t desiredCodec);
    bool ConfigureMftTypes();
    bool ConfigureCodecApi();
    bool ConvertBgraToNv12(ID3D11Texture2D* bgraTex);
    bool BuildInputSample(uint64_t timestampMs, Microsoft::WRL::ComPtr<IMFSample>& outSample);
    void DrainOutputSync(uint64_t timestampMs, uint32_t encodeUs, std::vector<EncodedPacket>& outPackets);
    void ExtractSampleBytes(IMFSample* sample, uint64_t timestampMs, uint32_t encodeUs, std::vector<EncodedPacket>& outPackets);

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;

    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> dxgi_manager_;
    UINT reset_token_ = 0;

    Microsoft::WRL::ComPtr<ID3D11VideoDevice> video_device_;
    Microsoft::WRL::ComPtr<ID3D11VideoContext> video_context_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> vp_enum_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessor> vp_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> nv12_tex_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> nv12_staging_; // Lazily created only for SW fallback
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> vp_out_view_;
    ID3D11Texture2D* cached_in_tex_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView> cached_in_view_;

    Microsoft::WRL::ComPtr<IMFTransform> mft_;
    Microsoft::WRL::ComPtr<IMFMediaEventGenerator> event_gen_;
    Microsoft::WRL::ComPtr<ICodecAPI> codec_api_;

    bool is_async_ = false;
    bool is_hardware_ = false;
    bool use_dxgi_buffers_ = false;
    bool intra_refresh_active_ = false;
    bool mf_started_ = false;
    bool need_input_ready_ = false;
    uint8_t active_codec_ = 1;
    std::string encoder_name_ = "None";

    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t fps_ = 60;
    uint64_t frame_index_ = 0;
    std::atomic<uint32_t> current_bitrate_kbps_{ 15000 };
    std::atomic<uint32_t> last_encode_us_{ 0 };
    std::atomic<bool> force_keyframe_{ false };
};

} // namespace aether
