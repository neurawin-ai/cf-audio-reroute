// Copyright 2026 NeuraWin Tech AB
// Licensed under the Apache License, Version 2.0
//
// Native PipeWire per-bus audio backend for cf-audio-reroute.
// Exposes each AAOS virtio-snd bus as an independent uncompressed 48 kHz PCM PipeWire node
// (e.g., cf-bus00-media, cf-bus01-nav, cf-bus02-notif, ...), bypassing WebRTC & Chromium.

#ifdef HAVE_PIPEWIRE

#include "audio_backend.h"
#include "ring_buffer.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace neurawin {
namespace {

spa_audio_format vios_to_spa_format(uint8_t fmt) {
    using F = vios::AudioStreamFormat;
    switch (static_cast<F>(fmt)) {
        case F::VIRTIO_SND_PCM_FMT_S8:    return SPA_AUDIO_FORMAT_S8;
        case F::VIRTIO_SND_PCM_FMT_U8:    return SPA_AUDIO_FORMAT_U8;
        case F::VIRTIO_SND_PCM_FMT_S16:   return SPA_AUDIO_FORMAT_S16_LE;
        case F::VIRTIO_SND_PCM_FMT_U16:   return SPA_AUDIO_FORMAT_U16_LE;
        case F::VIRTIO_SND_PCM_FMT_S24:   return SPA_AUDIO_FORMAT_S24_32_LE;
        case F::VIRTIO_SND_PCM_FMT_S32:   return SPA_AUDIO_FORMAT_S32_LE;
        case F::VIRTIO_SND_PCM_FMT_FLOAT: return SPA_AUDIO_FORMAT_F32_LE;
        default:                          return SPA_AUDIO_FORMAT_S16_LE;
    }
}

struct PwStreamSlot {
    StreamDescriptor desc;
    pw_stream* stream = nullptr;
    SpscRingBuffer ring{262144};
    std::atomic<bool> active{false};
    std::atomic<uint64_t> underruns{0};
    std::atomic<uint64_t> bytes_transferred{0};
    uint32_t frame_bytes = 4;
};

static void on_playback_process(void* userdata) {
    auto* slot = static_cast<PwStreamSlot*>(userdata);
    pw_buffer* b = pw_stream_dequeue_buffer(slot->stream);
    if (!b) return;

    spa_buffer* buf = b->buffer;
    uint8_t* dst = static_cast<uint8_t*>(buf->datas[0].data);
    if (!dst) {
        pw_stream_queue_buffer(slot->stream, b);
        return;
    }

    const uint32_t stride = slot->frame_bytes;
    uint32_t req_bytes = buf->datas[0].maxsize;
    if (b->requested > 0) {
        const uint32_t req_from_pw = static_cast<uint32_t>(b->requested * stride);
        if (req_from_pw > 0 && req_from_pw < req_bytes) {
            req_bytes = req_from_pw;
        }
    }
    req_bytes -= (req_bytes % stride);

    if (!slot->active.load(std::memory_order_acquire)) {
        std::memset(dst, 0, req_bytes);
    } else {
        const size_t got = slot->ring.read(dst, req_bytes);
        slot->bytes_transferred.fetch_add(got, std::memory_order_relaxed);
        if (got < req_bytes) {
            std::memset(dst + got, 0, req_bytes - got);
            if (got == 0) {
                slot->underruns.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    buf->datas[0].chunk->offset = 0;
    buf->datas[0].chunk->stride = static_cast<int32_t>(stride);
    buf->datas[0].chunk->size = req_bytes;
    pw_stream_queue_buffer(slot->stream, b);
}

static void on_capture_process(void* userdata) {
    auto* slot = static_cast<PwStreamSlot*>(userdata);
    pw_buffer* b = pw_stream_dequeue_buffer(slot->stream);
    if (!b) return;

    spa_buffer* buf = b->buffer;
    const uint8_t* src = static_cast<const uint8_t*>(buf->datas[0].data);
    if (src && buf->datas[0].chunk && buf->datas[0].chunk->size > 0 &&
        slot->active.load(std::memory_order_acquire)) {
        const uint32_t off = buf->datas[0].chunk->offset;
        const uint32_t sz = buf->datas[0].chunk->size;
        const size_t written = slot->ring.write(src + off, sz);
        slot->bytes_transferred.fetch_add(written, std::memory_order_relaxed);
    }
    pw_stream_queue_buffer(slot->stream, b);
}

static const pw_stream_events kPlaybackEvents = [] {
    pw_stream_events ev{};
    ev.version = PW_VERSION_STREAM_EVENTS;
    ev.process = on_playback_process;
    return ev;
}();

static const pw_stream_events kCaptureEvents = [] {
    pw_stream_events ev{};
    ev.version = PW_VERSION_STREAM_EVENTS;
    ev.process = on_capture_process;
    return ev;
}();

class PipeWireBackend final : public AudioBackend {
public:
    explicit PipeWireBackend(const BackendOptions& opts) : opts_(opts) {}

    ~PipeWireBackend() override {
        if (loop_) {
            pw_thread_loop_lock(loop_);
            for (auto& slot : slots_) {
                if (slot && slot->stream) {
                    pw_stream_destroy(slot->stream);
                    slot->stream = nullptr;
                }
            }
            pw_thread_loop_unlock(loop_);
            pw_thread_loop_stop(loop_);
            pw_thread_loop_destroy(loop_);
        }
        pw_deinit();
    }

    bool init(uint32_t num_streams) override {
        pw_init(nullptr, nullptr);
        loop_ = pw_thread_loop_new("cf-audio-pw", nullptr);
        if (!loop_) {
            std::cerr << "[pipewire] failed to create pw_thread_loop\n";
            return false;
        }
        if (pw_thread_loop_start(loop_) < 0) {
            std::cerr << "[pipewire] failed to start pw_thread_loop\n";
            return false;
        }
        slots_.resize(num_streams);
        for (uint32_t i = 0; i < num_streams; ++i) {
            slots_[i] = std::make_unique<PwStreamSlot>();
        }
        return true;
    }

    bool configure_stream(const StreamDescriptor& desc) override {
        if (desc.stream_id >= slots_.size()) return false;
        auto& slot = *slots_[desc.stream_id];

        pw_thread_loop_lock(loop_);
        if (slot.stream) {
            pw_stream_destroy(slot.stream);
            slot.stream = nullptr;
        }
        slot.desc = desc;
        slot.ring.reset();
        slot.active.store(false, std::memory_order_release);
        const uint32_t bps = std::max<uint32_t>(1, vios::format_bytes_per_sample(desc.format));
        slot.frame_bytes = bps * std::max<uint32_t>(1, desc.channels);

        const bool is_playback = (desc.direction == vios::AudioStreamDirection::VIRTIO_SND_D_OUTPUT);
        const char* media_role = "Music";
        if (desc.node_name.find("nav") != std::string::npos) media_role = "Navigation";
        else if (desc.node_name.find("notif") != std::string::npos) media_role = "Notification";
        else if (desc.node_name.find("phone") != std::string::npos) media_role = "Communication";
        else if (desc.node_name.find("assistant") != std::string::npos) media_role = "Assistant";
        else if (desc.node_name.find("system") != std::string::npos) media_role = "Alert";

        pw_properties* props = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio",
            PW_KEY_MEDIA_CATEGORY, is_playback ? "Playback" : "Capture",
            PW_KEY_MEDIA_ROLE, media_role,
            PW_KEY_APP_NAME, "cf-audio-reroute",
            PW_KEY_NODE_NAME, desc.node_name.c_str(),
            PW_KEY_NODE_DESCRIPTION, desc.node_name.c_str(),
            PW_KEY_NODE_LATENCY, "480/48000",
            nullptr);
        if (is_playback && !opts_.pipewire_target_sink.empty()) {
            pw_properties_set(props, PW_KEY_TARGET_OBJECT, opts_.pipewire_target_sink.c_str());
        } else if (!is_playback && !opts_.pipewire_target_source.empty()) {
            pw_properties_set(props, PW_KEY_TARGET_OBJECT, opts_.pipewire_target_source.c_str());
        }

        slot.stream = pw_stream_new_simple(
            pw_thread_loop_get_loop(loop_),
            desc.node_name.c_str(),
            props,
            is_playback ? &kPlaybackEvents : &kCaptureEvents,
            &slot);

        if (!slot.stream) {
            pw_thread_loop_unlock(loop_);
            std::cerr << "[pipewire] pw_stream_new_simple failed for " << desc.node_name << "\n";
            return false;
        }

        uint8_t param_buf[1024];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(param_buf, sizeof(param_buf));
        spa_audio_info_raw info{};
        info.format = vios_to_spa_format(desc.format);
        info.rate = desc.sample_rate;
        info.channels = desc.channels;
        if (desc.channels == 1) {
            info.position[0] = SPA_AUDIO_CHANNEL_MONO;
        } else if (desc.channels == 2) {
            info.position[0] = SPA_AUDIO_CHANNEL_FL;
            info.position[1] = SPA_AUDIO_CHANNEL_FR;
        }
        const spa_pod* params[1] = {
            spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info)
        };

        const uint32_t flags = PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS;
        const int rc = pw_stream_connect(
            slot.stream,
            is_playback ? PW_DIRECTION_OUTPUT : PW_DIRECTION_INPUT,
            PW_ID_ANY,
            static_cast<pw_stream_flags>(flags),
            params,
            1);

        if (rc == 0) {
            pw_stream_set_active(slot.stream, false);
        }
        pw_thread_loop_unlock(loop_);

        if (rc < 0) {
            std::cerr << "[pipewire] pw_stream_connect failed for " << desc.node_name << " rc=" << rc << "\n";
            return false;
        }
        if (opts_.verbose) {
            std::cout << "[pipewire] configured stream " << desc.stream_id << " (" << desc.node_name
                      << ") " << desc.sample_rate << " Hz " << int(desc.channels) << "ch\n";
        }
        return true;
    }

    bool prepare_stream(uint32_t stream_id) override {
        if (stream_id >= slots_.size()) return false;
        slots_[stream_id]->ring.reset();
        return true;
    }

    bool start_stream(uint32_t stream_id) override {
        if (stream_id >= slots_.size()) return false;
        auto& slot = *slots_[stream_id];
        slot.active.store(true, std::memory_order_release);
        if (slot.stream) {
            pw_thread_loop_lock(loop_);
            pw_stream_set_active(slot.stream, true);
            pw_thread_loop_unlock(loop_);
        }
        if (opts_.verbose) {
            std::cout << "[pipewire] START stream " << stream_id << " (" << slot.desc.node_name << ")\n";
        }
        return true;
    }

    bool stop_stream(uint32_t stream_id) override {
        if (stream_id >= slots_.size()) return false;
        auto& slot = *slots_[stream_id];
        slot.active.store(false, std::memory_order_release);
        if (slot.stream) {
            pw_thread_loop_lock(loop_);
            pw_stream_set_active(slot.stream, false);
            pw_thread_loop_unlock(loop_);
        }
        if (opts_.verbose) {
            std::cout << "[pipewire] STOP stream " << stream_id << " (" << slot.desc.node_name
                      << ") transferred=" << slot.bytes_transferred.load() << "B underruns=" << slot.underruns.load() << "\n";
        }
        return true;
    }

    bool release_stream(uint32_t stream_id) override {
        if (stream_id >= slots_.size()) return false;
        auto& slot = *slots_[stream_id];
        slot.active.store(false, std::memory_order_release);
        pw_thread_loop_lock(loop_);
        if (slot.stream) {
            pw_stream_destroy(slot.stream);
            slot.stream = nullptr;
        }
        pw_thread_loop_unlock(loop_);
        slot.ring.reset();
        return true;
    }

    uint32_t write_playback(uint32_t stream_id, const uint8_t* data, size_t len) override {
        if (stream_id >= slots_.size()) return 0;
        auto& slot = *slots_[stream_id];

        // Target ~40 ms ring fill (~7680 bytes @ 48 kHz 16-bit stereo) so guest AudioFlinger
        // stays hardware-clock-paced to the PipeWire sink without overflowing or causing XRuns.
        const size_t target_fill = std::max<size_t>(len * 3, 7680);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);

        size_t written = 0;
        while (written < len) {
            if (!slot.active.load(std::memory_order_acquire)) break;
            if (slot.ring.available_read() < target_fill ||
                std::chrono::steady_clock::now() >= deadline) {
                const size_t w = slot.ring.write(data + written, len - written);
                written += w;
                if (w == 0) {
                    if (std::chrono::steady_clock::now() >= deadline) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        return static_cast<uint32_t>(slot.ring.available_read());
    }

    uint32_t read_capture(uint32_t stream_id, uint8_t* data, size_t len) override {
        if (stream_id >= slots_.size()) {
            std::memset(data, 0, len);
            return 0;
        }
        auto& slot = *slots_[stream_id];
        const uint32_t bytes_per_sec = std::max<uint32_t>(1, slot.desc.sample_rate * slot.frame_bytes);
        const uint64_t expected_ms = (static_cast<uint64_t>(len) * 1000ULL) / bytes_per_sec;
        const auto timeout = std::chrono::milliseconds(std::max<uint64_t>(60, expected_ms * 3));
        const auto deadline = std::chrono::steady_clock::now() + timeout;

        size_t filled = 0;
        while (filled < len) {
            if (!slot.active.load(std::memory_order_acquire)) break;
            const size_t got = slot.ring.read(data + filled, len - filled);
            filled += got;
            if (filled < len) {
                if (std::chrono::steady_clock::now() >= deadline) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        if (filled < len) {
            std::memset(data + filled, 0, len - filled);
        }
        return static_cast<uint32_t>(slot.ring.available_read());
    }

    std::string name() const override { return "pipewire"; }

private:
    BackendOptions opts_;
    pw_thread_loop* loop_ = nullptr;
    std::vector<std::unique_ptr<PwStreamSlot>> slots_;
};

}  // namespace

std::unique_ptr<AudioBackend> create_pipewire_backend(const BackendOptions& opts) {
    return std::make_unique<PipeWireBackend>(opts);
}

}  // namespace neurawin

#endif  // HAVE_PIPEWIRE
