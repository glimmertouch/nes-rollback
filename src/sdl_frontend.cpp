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
    : sdl_guard_(SDL_INIT_VIDEO | (cfg.audio_sample_rate > 0.0 ? SDL_INIT_AUDIO : 0u)),
      key_mode_(cfg.key_mode) {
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

    renderer_.reset(SDL_CreateRenderer(window_.get(), -1, SDL_RENDERER_ACCELERATED));
    if (!renderer_) {
        renderer_.reset(SDL_CreateRenderer(window_.get(), -1, SDL_RENDERER_SOFTWARE));
    }
    if (!renderer_) {
        throw std::runtime_error(std::string("SDL_CreateRenderer failed: ") + SDL_GetError());
    }

    ensure_texture(cfg.width, cfg.height);

    if (cfg.audio_sample_rate > 0.0) {
        audio_sample_rate_ = cfg.audio_sample_rate;
        open_audio(audio_sample_rate_);
    }
}

SdlFrontend::~SdlFrontend() {
    close_audio();
}

void SdlFrontend::open_audio(double sample_rate) {
    close_audio();

    SDL_AudioSpec want{};
    SDL_AudioSpec have{};
    want.freq = static_cast<int>(std::lround(sample_rate));
    want.format = AUDIO_S16SYS;
    want.channels = 2;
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

bool SdlFrontend::poll_input(InputFrame& out) {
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
    out = InputFrame{};
    if (key_mode_ == KeyMode::kSolo) {
        // 单人 / 联机模式：WASD 与方向键均可控制本端手柄
        out.p1.up     = (keys[SDL_SCANCODE_W] != 0) || (keys[SDL_SCANCODE_UP] != 0);
        out.p1.down   = (keys[SDL_SCANCODE_S] != 0) || (keys[SDL_SCANCODE_DOWN] != 0);
        out.p1.left   = (keys[SDL_SCANCODE_A] != 0) || (keys[SDL_SCANCODE_LEFT] != 0);
        out.p1.right  = (keys[SDL_SCANCODE_D] != 0) || (keys[SDL_SCANCODE_RIGHT] != 0);
        out.p1.b      = (keys[SDL_SCANCODE_J] != 0);
        out.p1.a      = (keys[SDL_SCANCODE_K] != 0);
        out.p1.select = (keys[SDL_SCANCODE_TAB] != 0);
        out.p1.start  = (keys[SDL_SCANCODE_RETURN] != 0);
    } else {
        // 同机双人模式：1P 用 WASD+JK，2P 用 方向键+NM
        out.p1.up     = (keys[SDL_SCANCODE_W] != 0);
        out.p1.down   = (keys[SDL_SCANCODE_S] != 0);
        out.p1.left   = (keys[SDL_SCANCODE_A] != 0);
        out.p1.right  = (keys[SDL_SCANCODE_D] != 0);
        out.p1.b      = (keys[SDL_SCANCODE_J] != 0);
        out.p1.a      = (keys[SDL_SCANCODE_K] != 0);
        out.p1.select = (keys[SDL_SCANCODE_TAB] != 0);
        out.p1.start  = (keys[SDL_SCANCODE_RETURN] != 0);

        out.p2.up     = (keys[SDL_SCANCODE_UP] != 0);
        out.p2.down   = (keys[SDL_SCANCODE_DOWN] != 0);
        out.p2.left   = (keys[SDL_SCANCODE_LEFT] != 0);
        out.p2.right  = (keys[SDL_SCANCODE_RIGHT] != 0);
        out.p2.b      = (keys[SDL_SCANCODE_N] != 0) || (keys[SDL_SCANCODE_KP_1] != 0);
        out.p2.a      = (keys[SDL_SCANCODE_M] != 0) || (keys[SDL_SCANCODE_KP_2] != 0);
        out.p2.select = (keys[SDL_SCANCODE_RSHIFT] != 0);
        out.p2.start  = (keys[SDL_SCANCODE_SPACE] != 0) || (keys[SDL_SCANCODE_KP_ENTER] != 0);
    }

    out.rewind = (keys[SDL_SCANCODE_R] != 0);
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

    // 看门狗：仅在开播后连续 90 帧（~1.5s）彻底 0 字节消费时才重开，避免对 WSLg 短抖动误触发造成画面卡顿
    if (audio_started_) {
        if (queued >= last_queued_after_push_ && last_queued_after_push_ > 0) {
            ++stall_frames_;
            if (stall_frames_ >= 90) {
                std::cerr << "[WARN] Audio stream stalled (>1.5s); reopening device...\n";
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

void SdlFrontend::clear_audio() {
    if (audio_dev_ != 0) {
        // 倒带期间暂停声卡设备并清队列，避免空转欠载；松开 R 后由 queue_audio 重新预缓冲再开播
        SDL_PauseAudioDevice(audio_dev_, 1);
        SDL_ClearQueuedAudio(audio_dev_);
        audio_started_ = false;
        last_queued_after_push_ = 0;
        stall_frames_ = 0;
    }
}

void SdlFrontend::set_title(const std::string& title) {
    if (window_) {
        SDL_SetWindowTitle(window_.get(), title.c_str());
    }
}

uint32_t SdlFrontend::queued_audio_bytes() const noexcept {
    return (audio_dev_ != 0) ? SDL_GetQueuedAudioSize(audio_dev_) : 0;
}
