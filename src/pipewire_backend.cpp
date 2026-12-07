// Copyright 2026 NeuraWin Tech AB
// Licensed under the Apache License, Version 2.0
//
// Native PipeWire per-bus audio backend for cf-audio-reroute.
// Exposes each AAOS virtio-snd bus as an independent uncompressed 48 kHz PCM PipeWire node
// (cf-bus00-media, cf-bus01-nav, cf-bus02-notif, ..., cf-mic-in), bypassing WebRTC & Chromium.
//
// Architecture:
//   - Non-blocking ViOS TX ingress queues each guest period into a clean per-stream SPSC
//     staging buffer (accepting PREPARE pre-fill without dropping frames or blocking other buses).
//   - PipeWire's RT callback pulls clean PCM at the real USB DAC clock rate with zero locks.
//   - A lightweight completion worker sends ViOS IoStatusMsg replies as the DAC consumes each
//     period, naturally locking Android's virtual audio clock to the host hardware crystal.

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
#include <deque>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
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

void signal_efd(int efd) {
    if (efd >= 0) {
        const uint64_t one = 1;
        const ssize_t r = ::write(efd, &one, sizeof(one));
        (void)r;
    }
}

void drain_efd(int efd) {
    if (efd >= 0) {
        uint64_t val = 0;
        const ssize_t r = ::read(efd, &val, sizeof(val));
        (void)r;
    }
}

enum class StreamState : uint8_t {
    Idle = 0,
    Prepared = 1,
    Started = 2,
};

struct PendingPacket {
    uint32_t buffer_offset = 0;
    uint32_t original_len = 0;
    uint64_t end_pos = 0;  // Monotonic ring write_pos after this period's bytes
};

struct CompletedPacket {
    uint32_t buffer_offset = 0;
    uint32_t status = static_cast<uint32_t>(vios::AudioStatus::VIRTIO_SND_S_OK);
    uint32_t latency_bytes = 0;
    uint32_t consumed_length = 0;
};

struct PwStreamSlot {
    // Protects desc, stream, state, pending, and serializes non-RT ring production/flushes.
    // NEVER acquired by PipeWire's RT callbacks.
    std::mutex ctrl_mtx;
    StreamDescriptor desc;
    pw_stream* stream = nullptr;
    StreamState state = StreamState::Idle;
    std::deque<PendingPacket> pending;

    SpscRingBuffer ring{262144};
    int completion_efd = -1;  // Non-owning handle to backend's shared playback completion eventfd
    int rx_efd = -1;          // Owned eventfd for capture stream wakeups

    std::atomic<bool> running{false};
    std::atomic<uint64_t> flush_pos{0};
    std::atomic<uint32_t> frame_bytes{4};
    std::atomic<uint32_t> default_quantum_bytes{4096};
    std::atomic<bool> has_played_data{false};
    std::atomic<uint64_t> underruns{0};
    std::atomic<uint64_t> bytes_transferred{0};

    PwStreamSlot() {
        rx_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    }

    ~PwStreamSlot() {
        if (rx_efd >= 0) {
            close(rx_efd);
            rx_efd = -1;
        }
    }

    void wait_rx(int timeout_ms) const {
        if (rx_efd < 0) return;
        pollfd pfd{rx_efd, POLLIN, 0};
        if (poll(&pfd, 1, timeout_ms) > 0) {
            drain_efd(rx_efd);
        }
    }
};

// PipeWire RT playback callback: lock-free, pulls clean PCM at the USB DAC clock rate
// and wakes the completion worker as bytes are consumed.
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

    const uint32_t stride = std::max<uint32_t>(1, slot->frame_bytes.load(std::memory_order_acquire));
    uint32_t req_bytes = buf->datas[0].maxsize;
    if (b->requested > 0) {
        const uint64_t req_from_pw = b->requested * static_cast<uint64_t>(stride);
        if (req_from_pw > 0 && req_from_pw < req_bytes) {
            req_bytes = static_cast<uint32_t>(req_from_pw);
        }
    } else {
        const uint32_t fallback = slot->default_quantum_bytes.load(std::memory_order_acquire);
        if (fallback > 0 && fallback < req_bytes) {
            req_bytes = fallback;
        }
    }
    req_bytes -= (req_bytes % stride);

    // O(1), monotonic, idempotent flush of any stale bytes from before the last STOP/PREPARE.
    slot->ring.advance_read_to(slot->flush_pos.load(std::memory_order_acquire));

    size_t got = 0;
    if (!slot->running.load(std::memory_order_acquire)) {
        std::memset(dst, 0, req_bytes);
    } else {
        got = slot->ring.read(dst, req_bytes);
        slot->bytes_transferred.fetch_add(got, std::memory_order_relaxed);
        if (got > 0) {
            slot->has_played_data.store(true, std::memory_order_relaxed);
        }
        if (got < req_bytes) {
            std::memset(dst + got, 0, req_bytes - got);
            if (slot->has_played_data.load(std::memory_order_relaxed)) {
                slot->underruns.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    buf->datas[0].chunk->offset = 0;
    buf->datas[0].chunk->stride = static_cast<int32_t>(stride);
    buf->datas[0].chunk->size = req_bytes;
    pw_stream_queue_buffer(slot->stream, b);

    if (got > 0) {
        signal_efd(slot->completion_efd);
    }
}

static void on_capture_process(void* userdata) {
    auto* slot = static_cast<PwStreamSlot*>(userdata);
    pw_buffer* b = pw_stream_dequeue_buffer(slot->stream);
    if (!b) return;

    spa_buffer* buf = b->buffer;
    const uint8_t* src = static_cast<const uint8_t*>(buf->datas[0].data);
    if (src && buf->datas[0].chunk && buf->datas[0].chunk->size > 0 &&
        slot->running.load(std::memory_order_acquire)) {
        const uint32_t off = buf->datas[0].chunk->offset;
        const uint32_t sz = buf->datas[0].chunk->size;
        const size_t written = slot->ring.write(src + off, sz);
        slot->bytes_transferred.fetch_add(written, std::memory_order_relaxed);
    }
    pw_stream_queue_buffer(slot->stream, b);

    signal_efd(slot->rx_efd);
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
        stop_completion_worker();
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
        if (completion_efd_ >= 0) {
            close(completion_efd_);
            completion_efd_ = -1;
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

        completion_efd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (completion_efd_ < 0) {
            std::perror("[pipewire] eventfd");
            return false;
        }

        slots_.resize(num_streams);
        for (uint32_t i = 0; i < num_streams; ++i) {
            slots_[i] = std::make_unique<PwStreamSlot>();
            slots_[i]->completion_efd = completion_efd_;
        }

        worker_stop_.store(false, std::memory_order_release);
        completion_thread_ = std::thread([this]() { completion_loop(); });
        return true;
    }

    void set_playback_complete_cb(PlaybackCompleteFn cb) override {
        std::lock_guard<std::mutex> lk(cb_mtx_);
        complete_cb_ = std::move(cb);
    }

    bool configure_stream(const StreamDescriptor& desc) override {
        if (desc.stream_id >= slots_.size()) return false;
        auto& slot = *slots_[desc.stream_id];
        std::vector<CompletedPacket> flushed;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lk(slot.ctrl_mtx);
            ok = configure_locked(slot, desc, flushed);
        }
        emit_completions(flushed);
        return ok;
    }

    bool prepare_stream(uint32_t stream_id) override {
        if (stream_id >= slots_.size()) return false;
        auto& slot = *slots_[stream_id];
        std::vector<CompletedPacket> flushed;
        bool ok = true;
        {
            std::lock_guard<std::mutex> lk(slot.ctrl_mtx);
            if (!slot.stream && slot.desc.sample_rate > 0) {
                ok = configure_locked(slot, slot.desc, flushed);
            } else if (slot.stream && slot.ring.available_write() < 65536) {
                // Safeguard: if repeated STOP/PREPARE cycles without START filled the ring
                // with un-drained stale bytes, recreate the stream to reset cleanly.
                ok = configure_locked(slot, slot.desc, flushed, /*force_recreate=*/true);
            }
            if (ok) {
                drain_pending_locked(slot, flushed);
                slot.flush_pos.store(slot.ring.write_pos(), std::memory_order_release);
                slot.has_played_data.store(false, std::memory_order_relaxed);
                slot.state = StreamState::Prepared;
            }
        }
        emit_completions(flushed);
        return ok;
    }

    bool start_stream(uint32_t stream_id) override {
        if (stream_id >= slots_.size()) return false;
        auto& slot = *slots_[stream_id];
        std::vector<CompletedPacket> flushed;
        bool ok = true;
        {
            std::lock_guard<std::mutex> lk(slot.ctrl_mtx);
            if (!slot.stream && slot.desc.sample_rate > 0) {
                ok = configure_locked(slot, slot.desc, flushed);
            }
            if (ok) {
                slot.state = StreamState::Started;
                slot.running.store(true, std::memory_order_release);
                if (slot.stream) {
                    pw_thread_loop_lock(loop_);
                    pw_stream_set_active(slot.stream, true);
                    pw_thread_loop_unlock(loop_);
                }
                if (opts_.verbose) {
                    std::cout << "[pipewire] START stream " << stream_id << " (" << slot.desc.node_name
                              << ") prebuffered=" << effective_queued_bytes(slot) << "B\n";
                }
            }
        }
        emit_completions(flushed);
        return ok;
    }

    bool stop_stream(uint32_t stream_id) override {
        return stop_or_release(stream_id, /*log_stats=*/true);
    }

    bool release_stream(uint32_t stream_id) override {
        return stop_or_release(stream_id, /*log_stats=*/false);
    }

    void submit_playback(const PlaybackPacket& pkt) override {
        if (pkt.stream_id >= slots_.size()) {
            emit_one(pkt.buffer_offset,
                     static_cast<uint32_t>(vios::AudioStatus::VIRTIO_SND_S_BAD_MSG),
                     0, 0);
            return;
        }

        auto& slot = *slots_[pkt.stream_id];
        bool complete_now = false;
        uint32_t immediate_latency = 0;

        {
            std::lock_guard<std::mutex> lk(slot.ctrl_mtx);
            if (slot.state == StreamState::Idle) {
                // Late packet after STOP/RELEASE: complete immediately so tx_shm never leaks.
                complete_now = true;
            } else if (slot.ring.available_write() < pkt.pcm_len) {
                // Staging buffer full (e.g. host sink paused/unlinked): drop whole period
                // (never partial-write, preserving L/R frame alignment) and complete immediately.
                complete_now = true;
                immediate_latency = effective_queued_bytes(slot);
            } else {
                (void)slot.ring.write(pkt.pcm_data, pkt.pcm_len);
                const uint64_t end_pos = slot.ring.write_pos();
                slot.pending.push_back(PendingPacket{
                    pkt.buffer_offset,
                    pkt.original_len,
                    end_pos,
                });
                // Handle the rare case where RT callback already consumed up to end_pos
                // before we pushed the pending record.
                if (slot.ring.read_pos() >= end_pos) {
                    signal_efd(completion_efd_);
                }
            }
        }

        if (complete_now) {
            emit_one(pkt.buffer_offset,
                     static_cast<uint32_t>(vios::AudioStatus::VIRTIO_SND_S_OK),
                     immediate_latency,
                     pkt.original_len);
        }
    }

    uint32_t read_capture(uint32_t stream_id, uint8_t* data, size_t len) override {
        if (stream_id >= slots_.size()) {
            std::memset(data, 0, len);
            return 0;
        }
        auto& slot = *slots_[stream_id];
        slot.ring.advance_read_to(slot.flush_pos.load(std::memory_order_acquire));

        const uint32_t bps = std::max<uint32_t>(1, slot.frame_bytes.load(std::memory_order_acquire));
        uint32_t sample_rate = 48000;
        {
            std::lock_guard<std::mutex> lk(slot.ctrl_mtx);
            sample_rate = std::max<uint32_t>(8000, slot.desc.sample_rate);
        }
        const uint32_t bytes_per_sec = sample_rate * bps;
        const uint64_t expected_ms = (static_cast<uint64_t>(len) * 1000ULL) / bytes_per_sec;
        const auto timeout = std::chrono::milliseconds(std::max<uint64_t>(80, expected_ms * 4));
        const auto deadline = std::chrono::steady_clock::now() + timeout;

        size_t filled = 0;
        while (filled < len && slot.running.load(std::memory_order_acquire)) {
            const size_t got = slot.ring.read(data + filled, len - filled);
            filled += got;
            if (filled < len) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) break;
                const int rem_ms = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
                slot.wait_rx(std::max(1, rem_ms));
            }
        }
        if (filled < len) {
            std::memset(data + filled, 0, len - filled);
        }
        return effective_queued_bytes(slot);
    }

    std::string name() const override { return "pipewire"; }

private:
    static uint32_t effective_queued_bytes(const PwStreamSlot& slot) {
        const uint64_t w = slot.ring.write_pos();
        const uint64_t r = std::max(slot.ring.read_pos(), slot.flush_pos.load(std::memory_order_acquire));
        return (w > r) ? static_cast<uint32_t>(w - r) : 0;
    }

    static void drain_pending_locked(PwStreamSlot& slot, std::vector<CompletedPacket>& out) {
        while (!slot.pending.empty()) {
            const auto pc = slot.pending.front();
            slot.pending.pop_front();
            out.push_back(CompletedPacket{
                pc.buffer_offset,
                static_cast<uint32_t>(vios::AudioStatus::VIRTIO_SND_S_OK),
                0,
                pc.original_len,
            });
        }
    }

    bool configure_locked(PwStreamSlot& slot,
                          const StreamDescriptor& desc,
                          std::vector<CompletedPacket>& flushed,
                          bool force_recreate = false) {
        const uint32_t bps = std::max<uint32_t>(1, vios::format_bytes_per_sample(desc.format));
        const uint32_t frame_bytes = bps * std::max<uint32_t>(1, static_cast<uint32_t>(desc.channels));
        const uint32_t period_frames = (desc.period_bytes > 0) ? (desc.period_bytes / frame_bytes) : 1024;
        const uint32_t quantum_frames = std::clamp<uint32_t>(period_frames, 256, 1024);

        // Reuse the connected PipeWire node when audio format is unchanged — avoids
        // WirePlumber teardown/re-routing dropouts on guest ALSA XRUN recoveries.
        if (!force_recreate &&
            slot.stream &&
            slot.desc.direction == desc.direction &&
            slot.desc.sample_rate == desc.sample_rate &&
            slot.desc.channels == desc.channels &&
            slot.desc.format == desc.format &&
            slot.ring.available_write() >= 65536) {
            slot.desc = desc;
            slot.frame_bytes.store(frame_bytes, std::memory_order_release);
            slot.default_quantum_bytes.store(quantum_frames * frame_bytes, std::memory_order_release);
            if (opts_.verbose) {
                std::cout << "[pipewire] reused stream " << desc.stream_id << " (" << desc.node_name
                          << ") " << desc.sample_rate << " Hz " << int(desc.channels) << "ch"
                          << " period=" << desc.period_bytes << "B buf=" << desc.buffer_bytes << "B\n";
            }
            return true;
        }

        slot.running.store(false, std::memory_order_release);
        slot.state = StreamState::Idle;
        drain_pending_locked(slot, flushed);

        pw_thread_loop_lock(loop_);
        if (slot.stream) {
            pw_stream_destroy(slot.stream);
            slot.stream = nullptr;
        }
        // Safe to reset ring now: ctrl_mtx is held AND pw_stream_destroy has detached the RT thread.
        slot.ring.reset();
        slot.flush_pos.store(0, std::memory_order_release);
        slot.has_played_data.store(false, std::memory_order_relaxed);
        slot.desc = desc;
        slot.frame_bytes.store(frame_bytes, std::memory_order_release);
        slot.default_quantum_bytes.store(quantum_frames * frame_bytes, std::memory_order_release);

        const bool is_playback = (desc.direction == vios::AudioStreamDirection::VIRTIO_SND_D_OUTPUT);
        const char* media_role = "Music";
        if (desc.node_name.find("nav") != std::string::npos) media_role = "Navigation";
        else if (desc.node_name.find("notif") != std::string::npos) media_role = "Notification";
        else if (desc.node_name.find("phone") != std::string::npos) media_role = "Communication";
        else if (desc.node_name.find("assistant") != std::string::npos) media_role = "Assistant";
        else if (desc.node_name.find("system") != std::string::npos) media_role = "Alert";
        else if (!is_playback) media_role = "Communication";

        const std::string node_desc = "NeuraWin " + desc.node_name;
        const std::string latency_str = std::to_string(quantum_frames) + "/" + std::to_string(desc.sample_rate);
        pw_properties* props = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio",
            PW_KEY_MEDIA_CATEGORY, is_playback ? "Playback" : "Capture",
            PW_KEY_MEDIA_ROLE, media_role,
            PW_KEY_APP_NAME, desc.node_name.c_str(),
            PW_KEY_NODE_NAME, desc.node_name.c_str(),
            PW_KEY_NODE_DESCRIPTION, node_desc.c_str(),
            PW_KEY_NODE_LATENCY, latency_str.c_str(),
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
                      << " period=" << desc.period_bytes << "B buf=" << desc.buffer_bytes
                      << "B latency=" << latency_str << "\n";
        }
        return true;
    }

    bool stop_or_release(uint32_t stream_id, bool log_stats) {
        if (stream_id >= slots_.size()) return false;
        auto& slot = *slots_[stream_id];
        std::vector<CompletedPacket> flushed;
        {
            std::lock_guard<std::mutex> lk(slot.ctrl_mtx);
            slot.running.store(false, std::memory_order_release);
            slot.state = StreamState::Idle;
            signal_efd(slot.rx_efd);
            if (slot.stream) {
                pw_thread_loop_lock(loop_);
                pw_stream_set_active(slot.stream, false);
                pw_thread_loop_unlock(loop_);
            }
            drain_pending_locked(slot, flushed);
            slot.flush_pos.store(slot.ring.write_pos(), std::memory_order_release);
            if (log_stats && opts_.verbose) {
                std::cout << "[pipewire] STOP stream " << stream_id << " (" << slot.desc.node_name
                          << ") transferred=" << slot.bytes_transferred.load()
                          << "B underruns=" << slot.underruns.load()
                          << " flushed=" << flushed.size() << "\n";
            }
        }
        emit_completions(flushed);
        return true;
    }

    void emit_one(uint32_t offset, uint32_t status, uint32_t latency, uint32_t consumed) {
        std::lock_guard<std::mutex> lk(cb_mtx_);
        if (complete_cb_) {
            complete_cb_(offset, status, latency, consumed);
        }
    }

    void emit_completions(const std::vector<CompletedPacket>& batch) {
        if (batch.empty()) return;
        std::lock_guard<std::mutex> lk(cb_mtx_);
        if (!complete_cb_) return;
        for (const auto& c : batch) {
            complete_cb_(c.buffer_offset, c.status, c.latency_bytes, c.consumed_length);
        }
    }

    void completion_loop() {
        std::vector<CompletedPacket> batch;
        batch.reserve(16);
        while (!worker_stop_.load(std::memory_order_acquire)) {
            pollfd pfd{completion_efd_, POLLIN, 0};
            if (poll(&pfd, 1, 100) <= 0) continue;
            drain_efd(completion_efd_);

            batch.clear();
            for (auto& slot_ptr : slots_) {
                if (!slot_ptr) continue;
                auto& slot = *slot_ptr;
                std::lock_guard<std::mutex> lk(slot.ctrl_mtx);
                if (slot.pending.empty()) continue;

                const uint64_t consumed = slot.ring.read_pos();
                const uint32_t latency = effective_queued_bytes(slot);
                while (!slot.pending.empty() && consumed >= slot.pending.front().end_pos) {
                    const auto pc = slot.pending.front();
                    slot.pending.pop_front();
                    batch.push_back(CompletedPacket{
                        pc.buffer_offset,
                        static_cast<uint32_t>(vios::AudioStatus::VIRTIO_SND_S_OK),
                        latency,
                        pc.original_len,
                    });
                }
            }
            emit_completions(batch);
        }
    }

    void stop_completion_worker() {
        worker_stop_.store(true, std::memory_order_release);
        signal_efd(completion_efd_);
        if (completion_thread_.joinable()) {
            completion_thread_.join();
        }
    }

    BackendOptions opts_;
    pw_thread_loop* loop_ = nullptr;
    int completion_efd_ = -1;
    std::atomic<bool> worker_stop_{false};
    std::thread completion_thread_;
    std::mutex cb_mtx_;
    PlaybackCompleteFn complete_cb_;
    std::vector<std::unique_ptr<PwStreamSlot>> slots_;
};

}  // namespace

std::unique_ptr<AudioBackend> create_pipewire_backend(const BackendOptions& opts) {
    return std::make_unique<PipeWireBackend>(opts);
}

}  // namespace neurawin

#endif  // HAVE_PIPEWIRE
