#pragma once

#include <SDL2/SDL.h>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

// 纯 SDL2 窗口、键盘与推模式音频封装（零 libretro 依赖）。
// Lesson 02 扩展：增加 rewind 快捷键（R）与倒带时清空残余音频的 clear_audio()。
class SdlFrontend {
public:
    enum class KeyMode {
        kSolo,    // 单人 / 联机窗口：WASD 与方向键均可控制本端手柄
        kLocal2P, // 同机双人：1P 用 WASD+JK，2P 用 方向键+NM
    };

    struct Config {
        std::string title = "NES Frontend";
        unsigned width = 256;
        unsigned height = 240;
        int scale = 3;
        double audio_sample_rate = 44100.0;
        KeyMode key_mode = KeyMode::kSolo;
    };

    // 单个红白机手柄的 8 键状态
    struct PadState {
        bool up = false;
        bool down = false;
        bool left = false;
        bool right = false;
        bool b = false;
        bool a = false;
        bool select = false;
        bool start = false;
    };

    // 单帧本地输入快照：同时支持单窗口 1P + 2P 同屏操作与快捷键
    struct InputFrame {
        PadState p1{};
        PadState p2{};
        bool rewind = false; // 按住 R 键触发逐帧时光倒流
    };

    explicit SdlFrontend(const Config& cfg);
    ~SdlFrontend();

    SdlFrontend(const SdlFrontend&) = delete;
    SdlFrontend& operator=(const SdlFrontend&) = delete;
    SdlFrontend(SdlFrontend&&) = delete;
    SdlFrontend& operator=(SdlFrontend&&) = delete;

    // 轮询事件与键盘状态：返回 false 表示请求退出（关窗或按 Esc）
    bool poll_input(InputFrame& out);

    // 将一帧 XRGB8888 紧凑像素刷到窗口
    void present(const uint32_t* pixels, unsigned width, unsigned height);

    // 通过 SDL_QueueAudio 推送立体声 S16 PCM 采样（带预缓冲与上限保护）
    void queue_audio(std::span<const int16_t> samples);

    // 倒带开始时立刻清空声卡队列里残余的声音，避免留尾音
    void clear_audio();

    // 更新窗口标题（用于实时展示当前帧号 / 倒带状态）
    void set_title(const std::string& title);

    bool has_audio() const noexcept { return audio_dev_ != 0; }
    uint32_t queued_audio_bytes() const noexcept;
    uint32_t target_audio_bytes() const noexcept { return target_audio_bytes_; }

private:
    struct SdlGuard {
        explicit SdlGuard(uint32_t flags);
        ~SdlGuard();
        SdlGuard(const SdlGuard&) = delete;
        SdlGuard& operator=(const SdlGuard&) = delete;
    };
    struct WindowDeleter {
        void operator()(SDL_Window* p) const noexcept { SDL_DestroyWindow(p); }
    };
    struct RendererDeleter {
        void operator()(SDL_Renderer* p) const noexcept { SDL_DestroyRenderer(p); }
    };
    struct TextureDeleter {
        void operator()(SDL_Texture* p) const noexcept { SDL_DestroyTexture(p); }
    };

    void ensure_texture(unsigned width, unsigned height);
    void open_audio(double sample_rate);
    void close_audio() noexcept;

    SdlGuard sdl_guard_;
    std::unique_ptr<SDL_Window, WindowDeleter> window_;
    std::unique_ptr<SDL_Renderer, RendererDeleter> renderer_;
    std::unique_ptr<SDL_Texture, TextureDeleter> texture_;

    unsigned tex_w_ = 0;
    unsigned tex_h_ = 0;
    KeyMode key_mode_ = KeyMode::kSolo;

    double audio_sample_rate_ = 0.0;
    SDL_AudioDeviceID audio_dev_ = 0;
    bool audio_started_ = false;
    uint32_t target_audio_bytes_ = 0;
    uint32_t max_queued_audio_bytes_ = 0;
    uint32_t last_queued_after_push_ = 0;
    unsigned stall_frames_ = 0;
};
