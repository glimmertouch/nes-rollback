#include "sdl_frontend.hpp"

#include <cmath>
#include <iostream>
#include <stdexcept>

SdlFrontend::SdlGuard::SdlGuard(uint32_t flags) {
    if (SDL_Init(flags) != 0) {
        throw std::runtime_error(std::string("SDL_Init failed: ") + SDL_GetError());
    }
}

SdlFrontend::SdlGuard::~SdlGuard() {
    SDL_Quit();
}

SdlFrontend::SdlFrontend(const Config& cfg)
    : sdl_guard_(SDL_INIT_VIDEO | (cfg.audio_sample_rate > 0.0 ? SDL_INIT_AUDIO : 0u)) {
    // 像素游戏关闭插值模糊，保持清晰锐利像素边缘
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");

    const int win_w = static_cast<int>(cfg.width) * cfg.scale;
    const int win_h = static_cast<int>(cfg.height) * cfg.scale;
    window_.reset(SDL_CreateWindow(cfg.title.c_str(),
                                   SDL_WINDOWPOS_CENTERED,
                                   SDL_WINDOWPOS_CENTERED,
                                   win_w,
                                   win_h,
                                   SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE));
    if (!window_) {
        throw std::runtime_error(std::string("SDL_CreateWindow failed: ") + SDL_GetError());
    }

    // 优先硬件加速；若 WSLg 环境不可用则回退软件渲染
    renderer_.reset(SDL_CreateRenderer(window_.get(), -1, SDL_RENDERER_ACCELERATED));
    if (!renderer_) {
        renderer_.reset(SDL_CreateRenderer(window_.get(), -1, SDL_RENDERER_SOFTWARE));
    }
    if (!renderer_) {
        throw std::runtime_error(std::string("SDL_CreateRenderer failed: ") + SDL_GetError());
    }

    ensure_texture(cfg.width, cfg.height);

    // 打开推模式音频设备（若 WSL 声卡不可用，仅打印告警并静音继续运行）
    if (cfg.audio_sample_rate > 0.0) {
        audio_sample_rate_ = cfg.audio_sample_rate;
        open_audio(audio_sample_rate_);
    }
}

SdlFrontend::~SdlFrontend() {
    close_audio();
    // 成员按声明逆序自动销毁：texture_ -> renderer_ -> window_ -> sdl_guard_ (SDL_Quit)
}

void SdlFrontend::open_audio(double sample_rate) {
    close_audio();

    SDL_AudioSpec want{};
    SDL_AudioSpec have{};
    want.freq = static_cast<int>(std::lround(sample_rate));
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    // 1024 采样（~21ms）+ ~50ms 目标水位，兼顾按键音效低延迟与 WSLg 防欠载
    want.samples = 1024;
    want.callback = nullptr;

    audio_dev_ = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    if (audio_dev_ == 0) {
        std::cerr << "[WARN] SDL_OpenAudioDevice failed (continuing muted): "
                  << SDL_GetError() << "\n";
        return;
    }

    const uint32_t bytes_per_sec =
        static_cast<uint32_t>(have.freq) * have.channels * sizeof(int16_t);
    target_audio_bytes_ = bytes_per_sec / 20;
    max_queued_audio_bytes_ = (bytes_per_sec * 3) / 20;
    audio_started_ = false;
    last_queued_after_push_ = 0;
    stall_frames_ = 0;

    const char* drv = SDL_GetCurrentAudioDriver();
    std::cout << "AudioOut   : " << (drv ? drv : "unknown")
              << " " << have.freq << " Hz, chunk=" << have.samples << " samples\n";
}

void SdlFrontend::close_audio() noexcept {
    if (audio_dev_ != 0) {
        SDL_CloseAudioDevice(audio_dev_);
        audio_dev_ = 0;
    }
    audio_started_ = false;
    last_queued_after_push_ = 0;
    stall_frames_ = 0;
}

void SdlFrontend::ensure_texture(unsigned width, unsigned height) {
    if (texture_ && tex_w_ == width && tex_h_ == height) {
        return;
    }
    texture_.reset(SDL_CreateTexture(renderer_.get(),
                                     SDL_PIXELFORMAT_XRGB8888,
                                     SDL_TEXTUREACCESS_STREAMING,
                                     static_cast<int>(width),
                                     static_cast<int>(height)));
    if (!texture_) {
        throw std::runtime_error(std::string("SDL_CreateTexture failed: ") + SDL_GetError());
    }
    SDL_RenderSetLogicalSize(renderer_.get(),
                             static_cast<int>(width),
                             static_cast<int>(height));
    tex_w_ = width;
    tex_h_ = height;
}

bool SdlFrontend::poll_input(PadState& p1_out) {
    SDL_Event ev{};
    while (SDL_PollEvent(&ev) != 0) {
        if (ev.type == SDL_QUIT) {
            return false;
        }
        if (ev.type == SDL_KEYDOWN && ev.key.keysym.scancode == SDL_SCANCODE_ESCAPE) {
            return false;
        }
    }

    const Uint8* keys = SDL_GetKeyboardState(nullptr);
    p1_out.up     = (keys[SDL_SCANCODE_W] != 0) || (keys[SDL_SCANCODE_UP] != 0);
    p1_out.down   = (keys[SDL_SCANCODE_S] != 0) || (keys[SDL_SCANCODE_DOWN] != 0);
    p1_out.left   = (keys[SDL_SCANCODE_A] != 0) || (keys[SDL_SCANCODE_LEFT] != 0);
    p1_out.right  = (keys[SDL_SCANCODE_D] != 0) || (keys[SDL_SCANCODE_RIGHT] != 0);
    p1_out.b      = (keys[SDL_SCANCODE_J] != 0);
    p1_out.a      = (keys[SDL_SCANCODE_K] != 0);
    p1_out.select = (keys[SDL_SCANCODE_TAB] != 0);
    p1_out.start  = (keys[SDL_SCANCODE_RETURN] != 0);
    return true;
}

void SdlFrontend::present(const uint32_t* pixels, unsigned width, unsigned height) {
    if (!pixels || width == 0 || height == 0) {
        return;
    }
    ensure_texture(width, height);
    const int pitch = static_cast<int>(width * sizeof(uint32_t));
    SDL_UpdateTexture(texture_.get(), nullptr, pixels, pitch);
    SDL_RenderClear(renderer_.get());
    SDL_RenderCopy(renderer_.get(), texture_.get(), nullptr, nullptr);
    SDL_RenderPresent(renderer_.get());
}

void SdlFrontend::queue_audio(std::span<const int16_t> samples) {
    if (audio_dev_ == 0 || samples.empty()) {
        return;
    }
    const uint32_t queued = SDL_GetQueuedAudioSize(audio_dev_);

    // 看门狗：若开播后连续 ~20 帧（~330ms）队列一字节都没被消费，说明 WSLg PulseAudio 流卡死，自动重开恢复
    if (audio_started_) {
        if (queued >= last_queued_after_push_ && last_queued_after_push_ > 0) {
            ++stall_frames_;
            if (stall_frames_ >= 20) {
                std::cerr << "[WARN] Audio stream stalled (0 bytes drained for 20 frames); reopening device...\n";
                open_audio(audio_sample_rate_);
                if (audio_dev_ == 0) {
                    return;
                }
            }
        } else {
            stall_frames_ = 0;
        }
    }

    if (SDL_GetQueuedAudioSize(audio_dev_) > max_queued_audio_bytes_) {
        // 极端卡顿（如长时间拖动窗口）导致音频堆积超上限时清掉旧积压，重新对齐
        SDL_ClearQueuedAudio(audio_dev_);
    }
    SDL_QueueAudio(audio_dev_,
                   samples.data(),
                   static_cast<uint32_t>(samples.size_bytes()));

    last_queued_after_push_ = SDL_GetQueuedAudioSize(audio_dev_);
    if (!audio_started_ && last_queued_after_push_ >= target_audio_bytes_) {
        SDL_PauseAudioDevice(audio_dev_, 0);
        audio_started_ = true;
    }
}

uint32_t SdlFrontend::queued_audio_bytes() const noexcept {
    return (audio_dev_ != 0) ? SDL_GetQueuedAudioSize(audio_dev_) : 0;
}
