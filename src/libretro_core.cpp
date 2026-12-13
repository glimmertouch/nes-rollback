#include "libretro_core.hpp"

#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <stdexcept>

#include "libretro.h"

static_assert(LibretroCore::kBtnB      == (1u << RETRO_DEVICE_ID_JOYPAD_B));
static_assert(LibretroCore::kBtnSelect == (1u << RETRO_DEVICE_ID_JOYPAD_SELECT));
static_assert(LibretroCore::kBtnStart  == (1u << RETRO_DEVICE_ID_JOYPAD_START));
static_assert(LibretroCore::kBtnUp     == (1u << RETRO_DEVICE_ID_JOYPAD_UP));
static_assert(LibretroCore::kBtnDown   == (1u << RETRO_DEVICE_ID_JOYPAD_DOWN));
static_assert(LibretroCore::kBtnLeft   == (1u << RETRO_DEVICE_ID_JOYPAD_LEFT));
static_assert(LibretroCore::kBtnRight  == (1u << RETRO_DEVICE_ID_JOYPAD_RIGHT));
static_assert(LibretroCore::kBtnA      == (1u << RETRO_DEVICE_ID_JOYPAD_A));

namespace {

template <typename Fn>
Fn load_sym(void* handle, const char* name) {
    void* sym = dlsym(handle, name);
    if (!sym) {
        const char* err = dlerror();
        throw std::runtime_error(std::string("dlsym failed for ") + name + ": " +
                                 (err ? err : "unknown error"));
    }
    Fn fn{};
    static_assert(sizeof(Fn) == sizeof(void*));
    std::memcpy(&fn, &sym, sizeof(Fn));
    return fn;
}

} // namespace

struct LibretroCore::ApiTable {
    void (*init)() = nullptr;
    void (*deinit)() = nullptr;
    void (*set_environment)(retro_environment_t) = nullptr;
    void (*set_video_refresh)(retro_video_refresh_t) = nullptr;
    void (*set_audio_sample)(retro_audio_sample_t) = nullptr;
    void (*set_audio_sample_batch)(retro_audio_sample_batch_t) = nullptr;
    void (*set_input_poll)(retro_input_poll_t) = nullptr;
    void (*set_input_state)(retro_input_state_t) = nullptr;
    void (*set_port_device)(unsigned, unsigned) = nullptr;
    bool (*load_game)(const retro_game_info*) = nullptr;
    void (*unload_game)() = nullptr;
    void (*get_system_av_info)(retro_system_av_info*) = nullptr;
    void (*run)() = nullptr;
    size_t (*serialize_size)() = nullptr;
    bool (*serialize)(void*, size_t) = nullptr;
    bool (*unserialize)(const void*, size_t) = nullptr;
};

LibretroCore* LibretroCore::active_instance_ = nullptr;

LibretroCore::LibretroCore(const std::string& core_path)
    : api_(std::make_unique<ApiTable>()) {
    if (active_instance_ != nullptr) {
        throw std::runtime_error("Only one LibretroCore instance may be active per process");
    }

    dl_handle_ = dlopen(core_path.c_str(), RTLD_LAZY);
    if (!dl_handle_) {
        const char* err = dlerror();
        throw std::runtime_error("dlopen failed (" + core_path + "): " +
                                 (err ? err : "unknown error"));
    }

    try {
        api_->init                   = load_sym<void(*)()>(dl_handle_, "retro_init");
        api_->deinit                 = load_sym<void(*)()>(dl_handle_, "retro_deinit");
        api_->set_environment        = load_sym<void(*)(retro_environment_t)>(dl_handle_, "retro_set_environment");
        api_->set_video_refresh      = load_sym<void(*)(retro_video_refresh_t)>(dl_handle_, "retro_set_video_refresh");
        api_->set_audio_sample       = load_sym<void(*)(retro_audio_sample_t)>(dl_handle_, "retro_set_audio_sample");
        api_->set_audio_sample_batch = load_sym<void(*)(retro_audio_sample_batch_t)>(dl_handle_, "retro_set_audio_sample_batch");
        api_->set_input_poll         = load_sym<void(*)(retro_input_poll_t)>(dl_handle_, "retro_set_input_poll");
        api_->set_input_state        = load_sym<void(*)(retro_input_state_t)>(dl_handle_, "retro_set_input_state");
        api_->set_port_device        = load_sym<void(*)(unsigned, unsigned)>(dl_handle_, "retro_set_controller_port_device");
        api_->load_game              = load_sym<bool(*)(const retro_game_info*)>(dl_handle_, "retro_load_game");
        api_->unload_game            = load_sym<void(*)()>(dl_handle_, "retro_unload_game");
        api_->get_system_av_info     = load_sym<void(*)(retro_system_av_info*)>(dl_handle_, "retro_get_system_av_info");
        api_->run                    = load_sym<void(*)()>(dl_handle_, "retro_run");
        api_->serialize_size         = load_sym<size_t(*)()>(dl_handle_, "retro_serialize_size");
        api_->serialize              = load_sym<bool(*)(void*, size_t)>(dl_handle_, "retro_serialize");
        api_->unserialize            = load_sym<bool(*)(const void*, size_t)>(dl_handle_, "retro_unserialize");
    } catch (...) {
        dlclose(dl_handle_);
        dl_handle_ = nullptr;
        throw;
    }

    active_instance_ = this;

    // 必须在 retro_init 之前注册全部回调插槽
    api_->set_environment(&LibretroCore::cb_environment);
    api_->set_video_refresh(&LibretroCore::cb_video_refresh);
    api_->set_audio_sample(&LibretroCore::cb_audio_sample);
    api_->set_audio_sample_batch(&LibretroCore::cb_audio_sample_batch);
    api_->set_input_poll(&LibretroCore::cb_input_poll);
    api_->set_input_state(&LibretroCore::cb_input_state);

    api_->init();
    core_initialized_ = true;
}

LibretroCore::~LibretroCore() {
    if (game_loaded_ && api_ && api_->unload_game) {
        api_->unload_game();
        game_loaded_ = false;
    }
    if (core_initialized_ && api_ && api_->deinit) {
        api_->deinit();
        core_initialized_ = false;
    }
    if (active_instance_ == this) {
        active_instance_ = nullptr;
    }
    if (dl_handle_) {
        dlclose(dl_handle_);
        dl_handle_ = nullptr;
    }
}

bool LibretroCore::load_game(const std::string& rom_path) {
    if (game_loaded_) {
        api_->unload_game();
        game_loaded_ = false;
    }

    std::ifstream rom_file(rom_path, std::ios::binary | std::ios::ate);
    if (!rom_file) {
        return false;
    }
    const auto file_size = rom_file.tellg();
    if (file_size <= 0) {
        return false;
    }

    std::vector<char> rom_bytes(static_cast<size_t>(file_size));
    rom_file.seekg(0);
    if (!rom_file.read(rom_bytes.data(), file_size)) {
        return false;
    }

    retro_game_info info{};
    info.path = rom_path.c_str();
    info.data = rom_bytes.data();
    info.size = rom_bytes.size();

    if (!api_->load_game(&info)) {
        return false;
    }
    game_loaded_ = true;

    api_->set_port_device(0, RETRO_DEVICE_JOYPAD);
    api_->set_port_device(1, RETRO_DEVICE_JOYPAD);

    retro_system_av_info raw_av{};
    api_->get_system_av_info(&raw_av);
    if (raw_av.timing.fps > 1.0) {
        av_info_.fps = raw_av.timing.fps;
    }
    if (raw_av.timing.sample_rate > 1.0) {
        av_info_.sample_rate = raw_av.timing.sample_rate;
    }
    if (raw_av.geometry.base_width > 0 && raw_av.geometry.base_height > 0) {
        av_info_.base_width = raw_av.geometry.base_width;
        av_info_.base_height = raw_av.geometry.base_height;
    }

    audio_buf_.reserve(4096);
    return true;
}

void LibretroCore::step(uint16_t p1_mask, uint16_t p2_mask) {
    joypad_mask_[0] = p1_mask;
    joypad_mask_[1] = p2_mask;
    audio_buf_.clear();
    api_->run();
}

LibretroCore::FrameView LibretroCore::latest_frame() const noexcept {
    if (framebuffer_.empty()) {
        return {};
    }
    return FrameView{framebuffer_.data(), frame_w_, frame_h_};
}

size_t LibretroCore::serialize_size() const {
    return api_->serialize_size();
}

bool LibretroCore::save_state(std::span<uint8_t> dst) const {
    return api_->serialize(dst.data(), dst.size());
}

bool LibretroCore::load_state(std::span<const uint8_t> src) {
    return api_->unserialize(src.data(), src.size());
}

// ---- 静态 C 回调跳板 ----

bool LibretroCore::cb_environment(unsigned cmd, void* data) {
    return active_instance_ ? active_instance_->handle_environment(cmd, data) : false;
}

void LibretroCore::cb_video_refresh(const void* data, unsigned width, unsigned height, size_t pitch) {
    if (active_instance_) {
        active_instance_->handle_video_refresh(data, width, height, pitch);
    }
}

void LibretroCore::cb_audio_sample(int16_t left, int16_t right) {
    if (active_instance_) {
        active_instance_->handle_audio_sample(left, right);
    }
}

size_t LibretroCore::cb_audio_sample_batch(const int16_t* data, size_t frames) {
    return active_instance_ ? active_instance_->handle_audio_batch(data, frames) : frames;
}

void LibretroCore::cb_input_poll() {}

int16_t LibretroCore::cb_input_state(unsigned port, unsigned device, unsigned /*index*/, unsigned id) {
    return active_instance_ ? active_instance_->handle_input_state(port, device, id) : 0;
}

// ---- 实例成员回调处理 ----

bool LibretroCore::handle_environment(unsigned cmd, void* data) {
    if (cmd == RETRO_ENVIRONMENT_SET_PIXEL_FORMAT && data != nullptr) {
        const auto fmt = *static_cast<const enum retro_pixel_format*>(data);
        return fmt == RETRO_PIXEL_FORMAT_XRGB8888;
    }
    if (cmd == RETRO_ENVIRONMENT_GET_INPUT_BITMASKS) {
        return true;
    }
    return false;
}

void LibretroCore::handle_video_refresh(const void* data, unsigned width, unsigned height, size_t pitch) {
    if (!data || width == 0 || height == 0) {
        return; // 重复帧（nullptr）保持上一帧像素不变
    }
    frame_w_ = width;
    frame_h_ = height;
    framebuffer_.resize(static_cast<size_t>(width) * height);

    const auto* src = static_cast<const uint8_t*>(data);
    const size_t row_bytes = static_cast<size_t>(width) * sizeof(uint32_t);
    for (unsigned y = 0; y < height; ++y) {
        std::memcpy(&framebuffer_[static_cast<size_t>(y) * width],
                    src + static_cast<size_t>(y) * pitch,
                    row_bytes);
    }
}

void LibretroCore::handle_audio_sample(int16_t left, int16_t right) {
    audio_buf_.push_back(left);
    audio_buf_.push_back(right);
}

size_t LibretroCore::handle_audio_batch(const int16_t* data, size_t frames) {
    if (data && frames > 0) {
        const size_t count = frames * 2; // 立体声交错：每帧含 L/R 两个 int16_t
        audio_buf_.insert(audio_buf_.end(), data, data + count);
    }
    return frames;
}

int16_t LibretroCore::handle_input_state(unsigned port, unsigned device, unsigned id) const {
    if (port >= 2 || device != RETRO_DEVICE_JOYPAD) {
        return 0;
    }
    if (id == RETRO_DEVICE_ID_JOYPAD_MASK) {
        return static_cast<int16_t>(joypad_mask_[port]);
    }
    if (id < 16) {
        return (joypad_mask_[port] & (1u << id)) ? 1 : 0;
    }
    return 0;
}
