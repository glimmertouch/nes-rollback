#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

// 纯 C++20 Libretro 核心封装（零 SDL 依赖），负责 .so 加载、回调跳板、步进与快照。
class LibretroCore {
public:
    // 与 libretro.h 中 RETRO_DEVICE_ID_JOYPAD_* 位号严格一致（在 .cpp 中 static_assert 校验）
    static constexpr uint16_t kBtnB      = 1u << 0;
    static constexpr uint16_t kBtnSelect = 1u << 2;
    static constexpr uint16_t kBtnStart  = 1u << 3;
    static constexpr uint16_t kBtnUp     = 1u << 4;
    static constexpr uint16_t kBtnDown   = 1u << 5;
    static constexpr uint16_t kBtnLeft   = 1u << 6;
    static constexpr uint16_t kBtnRight  = 1u << 7;
    static constexpr uint16_t kBtnA      = 1u << 8;

    struct AvInfo {
        double fps = 60.0;
        double sample_rate = 44100.0;
        unsigned base_width = 256;
        unsigned base_height = 240;
    };

    struct FrameView {
        const uint32_t* pixels = nullptr; // XRGB8888 紧凑行缓冲
        unsigned width = 0;
        unsigned height = 0;
    };

    explicit LibretroCore(const std::string& core_path);
    ~LibretroCore();

    // 单个 .so 在进程内持有全局静态状态且绑定了静态跳板指针，显式禁止拷贝与移动
    LibretroCore(const LibretroCore&) = delete;
    LibretroCore& operator=(const LibretroCore&) = delete;
    LibretroCore(LibretroCore&&) = delete;
    LibretroCore& operator=(LibretroCore&&) = delete;

    // 读取 .nes 卡带并插槽上电，同时获取音视频参数
    bool load_game(const std::string& rom_path);

    // 注入本帧 1P/2P 按键位图并推进 1 帧模拟
    void step(uint16_t p1_mask, uint16_t p2_mask = 0);

    AvInfo av_info() const noexcept { return av_info_; }
    FrameView latest_frame() const noexcept;

    // 取出本帧产生的立体声 S16 PCM 采样（[L0, R0, L1, R1, ...]）
    std::span<const int16_t> audio_samples() const noexcept { return audio_buf_; }

    // 快照接口（第 2 关倒带与第 4 关回滚直接复用）
    size_t serialize_size() const;
    bool save_state(std::span<uint8_t> dst) const;
    bool load_state(std::span<const uint8_t> src);

private:
    struct ApiTable;

    // C ABI 静态跳板函数：转发到当前活动实例
    static bool cb_environment(unsigned cmd, void* data);
    static void cb_video_refresh(const void* data, unsigned width, unsigned height, size_t pitch);
    static void cb_audio_sample(int16_t left, int16_t right);
    static size_t cb_audio_sample_batch(const int16_t* data, size_t frames);
    static void cb_input_poll();
    static int16_t cb_input_state(unsigned port, unsigned device, unsigned index, unsigned id);

    // 实例成员回调处理
    bool handle_environment(unsigned cmd, void* data);
    void handle_video_refresh(const void* data, unsigned width, unsigned height, size_t pitch);
    void handle_audio_sample(int16_t left, int16_t right);
    size_t handle_audio_batch(const int16_t* data, size_t frames);
    int16_t handle_input_state(unsigned port, unsigned device, unsigned id) const;

    static LibretroCore* active_instance_;

    void* dl_handle_ = nullptr;
    std::unique_ptr<ApiTable> api_;
    bool core_initialized_ = false;
    bool game_loaded_ = false;

    AvInfo av_info_{};
    uint16_t joypad_mask_[2] = {0, 0};

    unsigned frame_w_ = 0;
    unsigned frame_h_ = 0;
    std::vector<uint32_t> framebuffer_;
    std::vector<int16_t> audio_buf_;
};
