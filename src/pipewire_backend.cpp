// Copyright 2026 NeuraWin Tech AB
// Licensed under the Apache License, Version 2.0
//
// Native PipeWire per-bus audio backend for cf-audio-reroute.
// Exposes each AAOS virtio-snd bus as an independent uncompressed 48 kHz PCM PipeWire node
// (cf-bus00-media, cf-bus01-nav, cf-bus02-notif, ..., cf-mic-in), bypassing WebRTC & Chromium.
// Uses lock-free SPSC ring buffers + Linux eventfd wakeups from PipeWire's RT callback for
// low-jitter, hardware-clock-paced ViOS I/O with zero mutex contention on the audio thread.

#ifdef HAVE_PIPEWIRE

#include "audio_backend.h"
#include "ring_buffer.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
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
    int wake_efd = -1;
    std::atomic<bool> active{false};
    std::atomic<bool> primed{false};
    std::atomic<bool> flush_requested{false};
    std::atomic<size_t> flush_to_pos{0};
    std::atomic<uint64_t> underruns{0};
    std::atomic<uint64_t> overruns{0};
    std::atomic<uint64_t> bytes_transferred{0};
    uint32_t frame_bytes = 4;

    PwStreamSlot() {
        wake_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    }

    ~PwStreamSlot() {
        if (wake_efd >= 0) {
            close(wake_efd);
            wake_efd = -1;
        }
    }

    void signal_rt() const {
        if (wake_efd >= 0) {
            const uint64_t one = 1;
            const ssize_t r = ::write(wake_efd, &one, sizeof(one));
            (void)r;
        }
    }

    void wait_rt(int timeout_ms) const {
        if (wake_efd < 0) return;
        pollfd pfd{wake_efd, POLLIN, 0};
        if (poll(&pfd, 1, timeout_ms) > 0) {
            uint64_t val = 0;
            const ssize_t r = ::read(wake_efd, &val, sizeof(val));
            (void)r;
        }
    }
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

    if (slot->flush_requested.exchange(false, std::memory_order_acq_rel)) {
        slot->ring.advance_read_to(slot->flush_to_pos.load(std::memory_order_acquire));
        slot->primed.store(false, std::memory_order_release);
    }

    if (!slot->active.load(std::memory_order_acquire)) {
        std::memset(dst, 0, req_bytes);
    } else {
        // Wait for a 2-quantum pre-roll (~42 ms) before draining so scheduling jitter
        // between crosvm and PipeWire never drains the ring buffer dry.
        if (!slot->primed.load(std::memory_order_acquire)) {
            if (slot->ring.available_read() >= std::max<size_t>(req_bytes * 2, 8192)) {
                slot->primed.store(true, std::memory_order_release);
            } else {
                std::memset(dst, 0, req_bytes);
                buf->datas[0].chunk->offset = 0;
                buf->datas[0].chunk->stride = static_cast<int32_t>(stride);
                buf->datas[0].chunk->size = req_bytes;
                pw_stream_queue_buffer(slot->stream, b);
                return;
            }
        }

        // Gentle clock-drift guard: if guest software clock runs ahead of the USB DAC
        // crystal over long playback (>256 ms queued), O(1)-skip excess whole frames
        // back down to ~128 ms so latency stays bounded without jarring skips.
        const size_t max_cushion = std::max<size_t>(req_bytes * 12, 49152);
        const size_t avail = slot->ring.available_read();
        if (avail > max_cushion) {
            size_t excess = avail - std::max<size_t>(req_bytes * 6, 24576);
            excess -= (excess % stride);
            slot->ring.skip(excess);
            slot->overruns.fetch_add(1, std::memory_order_relaxed);
        }

        const size_t got = slot->ring.read(dst, req_bytes);
        slot->bytes_transferred.fetch_add(got, std::memory_order_relaxed);
        if (got < req_bytes) {
            std::memset(dst + got, 0, req_bytes - got);
            slot->underruns.fetch_add(1, std::memory_order_relaxed);
            slot->primed.store(false, std::memory_order_release);
        }
    }

    buf->datas[0].chunk->offset = 0;
    buf->datas[0].chunk->stride = static_cast<int32_t>(stride);
    buf->datas[0].chunk->size = req_bytes;
    pw_stream_queue_buffer(slot->stream, b);

    // Lock-free wakeup of ViOS TX thread when hardware DAC drains a quantum
    slot->signal_rt();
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

    // Lock-free wakeup of ViOS RX thread as soon as USB mic frames arrive
    slot->signal_rt();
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

        // Keep the existing connected PipeWire node alive when format/rate/channels
        // are unchanged — avoids WirePlumber teardown/re-routing dropouts on guest
        // ALSA XRUN recoveries (STOP -> RELEASE -> SET_PARAMS -> PREPARE -> START).
        if (slot.stream &&
            slot.desc.direction == desc.direction &&
            slot.desc.sample_rate == desc.sample_rate &&
            slot.desc.channels == desc.channels &&
            slot.desc.format == desc.format) {
            slot.desc = desc;
            if (opts_.verbose) {
                std::cout << "[pipewire] reused stream " << desc.stream_id << " (" << desc.node_name
                          << ") " << desc.sample_rate << " Hz " << int(desc.channels) << "ch"
                          << " period=" << desc.period_bytes << "B buf=" << desc.buffer_bytes << "B\n";
            }
            return true;
        }

        pw_thread_loop_lock(loop_);
        if (slot.stream) {
            pw_stream_destroy(slot.stream);
            slot.stream = nullptr;
        }
        slot.active.store(false, std::memory_order_release);
        slot.primed.store(false, std::memory_order_release);
        slot.flush_requested.store(false, std::memory_order_release);
        slot.desc = desc;
        slot.ring.reset();
        const uint32_t bps = std::max<uint32_t>(1, vios::format_bytes_per_sample(desc.format));
        slot.frame_bytes = bps * std::max<uint32_t>(1, desc.channels);

        const bool is_playback = (desc.direction == vios::AudioStreamDirection::VIRTIO_SND_D_OUTPUT);
        const char* media_role = "Music";
        if (desc.node_name.find("nav") != std::string::npos) media_role = "Navigation";
        else if (desc.node_name.find("notif") != std::string::npos) media_role = "Notification";
        else if (desc.node_name.find("phone") != std::string::npos) media_role = "Communication";
        else if (desc.node_name.find("assistant") != std::string::npos) media_role = "Assistant";
        else if (desc.node_name.find("system") != std::string::npos) media_role = "Alert";
        else if (!is_playback) media_role = "Communication";

        // Use the bus node_name as APP_NAME so `wpctl status` and `pw-top` display each
        // AAOS bus explicitly (cf-bus00-media, cf-bus01-nav, cf-mic-in, ...).
        const std::string node_desc = "NeuraWin " + desc.node_name;
        pw_properties* props = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio",
            PW_KEY_MEDIA_CATEGORY, is_playback ? "Playback" : "Capture",
            PW_KEY_MEDIA_ROLE, media_role,
            PW_KEY_APP_NAME, desc.node_name.c_str(),
            PW_KEY_NODE_NAME, desc.node_name.c_str(),
            PW_KEY_NODE_DESCRIPTION, node_desc.c_str(),
            PW_KEY_NODE_LATENCY, "1024/48000",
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
                      << ") " << desc.sample_rate << " Hz " << int(desc.channels) << "ch"
                      << " period=" << desc.period_bytes << "B buf=" << desc.buffer_bytes << "B\n";
        }
        return true;
    }

    bool prepare_stream(uint32_t stream_id) override {
        if (stream_id >= slots_.size()) return false;
        auto& slot = *slots_[stream_id];
        if (!slot.stream && slot.desc.sample_rate > 0) {
            if (!configure_stream(slot.desc)) return false;
        }
        // Snapshot current write_pos so the consumer thread flushes only stale bytes
        // without racing on SPSC pointers or discarding newly started stream frames.
        slot.flush_to_pos.store(slot.ring.write_pos(), std::memory_order_release);
        slot.flush_requested.store(true, std::memory_order_release);
        slot.primed.store(false, std::memory_order_release);
        return true;
    }

    bool start_stream(uint32_t stream_id) override {
        if (stream_id >= slots_.size()) return false;
        auto& slot = *slots_[stream_id];
        if (!slot.stream && slot.desc.sample_rate > 0) {
            if (!configure_stream(slot.desc)) return false;
        }
        slot.primed.store(false, std::memory_order_release);
        slot.active.store(true, std::memory_order_release);
        if (slot.stream) {
            pw_thread_loop_lock(loop_);
            pw_stream_set_active(slot.stream, true);
            pw_thread_loop_unlock(loop_);
        }
        if (opts_.verbose) {
            std::cout << "[pipewire] START stream " << stream_id << " (" << slot.desc.node_name
                      << ") stream_ok=" << (slot.stream != nullptr) << "\n";
        }
        return true;
    }

    bool stop_stream(uint32_t stream_id) override {
        if (stream_id >= slots_.size()) return false;
        auto& slot = *slots_[stream_id];
        slot.active.store(false, std::memory_order_release);
        slot.signal_rt();
        if (slot.stream) {
            pw_thread_loop_lock(loop_);
            pw_stream_set_active(slot.stream, false);
            pw_thread_loop_unlock(loop_);
        }
        if (opts_.verbose) {
            std::cout << "[pipewire] STOP stream " << stream_id << " (" << slot.desc.node_name
                      << ") transferred=" << slot.bytes_transferred.load()
                      << "B underruns=" << slot.underruns.load()
                      << " overruns=" << slot.overruns.load() << "\n";
        }
        return true;
    }

    bool release_stream(uint32_t stream_id) override {
        if (stream_id >= slots_.size()) return false;
        auto& slot = *slots_[stream_id];
        slot.active.store(false, std::memory_order_release);
        slot.signal_rt();
        if (slot.stream) {
            pw_thread_loop_lock(loop_);
            pw_stream_set_active(slot.stream, false);
            pw_thread_loop_unlock(loop_);
        }
        slot.flush_to_pos.store(slot.ring.write_pos(), std::memory_order_release);
        slot.flush_requested.store(true, std::memory_order_release);
        return true;
    }

    uint32_t write_playback(uint32_t stream_id, const uint8_t* data, size_t len) override {
        if (stream_id >= slots_.size()) return 0;
        auto& slot = *slots_[stream_id];
        if (!slot.active.load(std::memory_order_acquire)) {
            return 0;
        }

        (void)slot.ring.write(data, len);

        // Gently pace ViOS TX against PipeWire's real USB DAC clock once >= 3 quanta
        // (~64 ms) are buffered, matching ALSA's hardware-paced backpressure and
        // reporting real queued latency_bytes back to crosvm / AudioFlinger.
        const size_t high_water = std::max<size_t>(len * 3, 12288);
        if (slot.ring.available_read() > high_water) {
            const uint32_t bytes_per_sec = std::max<uint32_t>(1, slot.desc.sample_rate * slot.frame_bytes);
            const uint64_t expected_ms = std::max<uint64_t>(20, (static_cast<uint64_t>(len) * 1000ULL) / bytes_per_sec);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(expected_ms * 2);
            while (slot.active.load(std::memory_order_acquire) &&
                   slot.ring.available_read() > high_water) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) break;
                const int rem_ms = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
                slot.wait_rt(std::max(1, rem_ms));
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
        if (slot.flush_requested.exchange(false, std::memory_order_acq_rel)) {
            slot.ring.advance_read_to(slot.flush_to_pos.load(std::memory_order_acquire));
        }
        const uint32_t bytes_per_sec = std::max<uint32_t>(1, slot.desc.sample_rate * slot.frame_bytes);
        const uint64_t expected_ms = (static_cast<uint64_t>(len) * 1000ULL) / bytes_per_sec;
        const auto timeout = std::chrono::milliseconds(std::max<uint64_t>(80, expected_ms * 4));
        const auto deadline = std::chrono::steady_clock::now() + timeout;

        size_t filled = 0;
        while (filled < len && slot.active.load(std::memory_order_acquire)) {
            const size_t got = slot.ring.read(data + filled, len - filled);
            filled += got;
            if (filled < len) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) break;
                const int rem_ms = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
                slot.wait_rt(std::max(1, rem_ms));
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
