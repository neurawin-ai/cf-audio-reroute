// Copyright 2026 NeuraWin Tech AB
// Licensed under the Apache License, Version 2.0
//
// ALSA / Virtual ALSA (snd-aloop) backend for cf-audio-reroute.
// Supports either a shared ALSA device (e.g., "default", "pipewire", "plughw:MM1,0")
// or per-bus snd-aloop subdevices ("hw:Loopback,0,<bus_index>") for DSP/AEC tapping.

#ifdef HAVE_ALSA

#include "audio_backend.h"

#include <alsa/asoundlib.h>

#include <algorithm>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace neurawin {
namespace {

snd_pcm_format_t vios_to_alsa_format(uint8_t fmt) {
    using F = vios::AudioStreamFormat;
    switch (static_cast<F>(fmt)) {
        case F::VIRTIO_SND_PCM_FMT_S8:    return SND_PCM_FORMAT_S8;
        case F::VIRTIO_SND_PCM_FMT_U8:    return SND_PCM_FORMAT_U8;
        case F::VIRTIO_SND_PCM_FMT_S16:   return SND_PCM_FORMAT_S16_LE;
        case F::VIRTIO_SND_PCM_FMT_U16:   return SND_PCM_FORMAT_U16_LE;
        case F::VIRTIO_SND_PCM_FMT_S24:   return SND_PCM_FORMAT_S24_LE;
        case F::VIRTIO_SND_PCM_FMT_S32:   return SND_PCM_FORMAT_S32_LE;
        case F::VIRTIO_SND_PCM_FMT_FLOAT: return SND_PCM_FORMAT_FLOAT_LE;
        default:                          return SND_PCM_FORMAT_S16_LE;
    }
}

struct AlsaSlot {
    std::mutex mtx;
    StreamDescriptor desc;
    snd_pcm_t* pcm = nullptr;
    uint32_t frame_bytes = 4;
    std::string device_name;
};

class AlsaBackend final : public AudioBackend {
public:
    explicit AlsaBackend(const BackendOptions& opts) : opts_(opts) {}

    ~AlsaBackend() override {
        for (auto& slot : slots_) {
            if (!slot) continue;
            std::lock_guard<std::mutex> lk(slot->mtx);
            if (slot->pcm) {
                snd_pcm_close(slot->pcm);
                slot->pcm = nullptr;
            }
        }
    }

    bool init(uint32_t num_streams) override {
        slots_.resize(num_streams);
        for (uint32_t i = 0; i < num_streams; ++i) {
            slots_[i] = std::make_unique<AlsaSlot>();
        }
        return true;
    }

    void set_playback_complete_cb(PlaybackCompleteFn cb) override {
        std::lock_guard<std::mutex> lk(cb_mtx_);
        complete_cb_ = std::move(cb);
    }

    bool configure_stream(const StreamDescriptor& desc) override {
        if (desc.stream_id >= slots_.size()) return false;
        auto& slot = *slots_[desc.stream_id];
        std::lock_guard<std::mutex> lk(slot.mtx);

        if (slot.pcm) {
            snd_pcm_close(slot.pcm);
            slot.pcm = nullptr;
        }
        slot.desc = desc;
        const uint32_t bps = std::max<uint32_t>(1, vios::format_bytes_per_sample(desc.format));
        slot.frame_bytes = bps * std::max<uint32_t>(1, static_cast<uint32_t>(desc.channels));

        const bool is_playback = (desc.direction == vios::AudioStreamDirection::VIRTIO_SND_D_OUTPUT);
        if (opts_.alsa_per_bus_loopback && is_playback) {
            slot.device_name = "hw:Loopback,0," + std::to_string(desc.hda_fn_nid);
        } else if (!is_playback && !opts_.alsa_capture_device.empty()) {
            slot.device_name = opts_.alsa_capture_device;
        } else {
            slot.device_name = opts_.alsa_device;
        }

        const int rc = snd_pcm_open(
            &slot.pcm,
            slot.device_name.c_str(),
            is_playback ? SND_PCM_STREAM_PLAYBACK : SND_PCM_STREAM_CAPTURE,
            0);
        if (rc < 0) {
            std::cerr << "[alsa] snd_pcm_open(" << slot.device_name << ") failed: "
                      << snd_strerror(rc) << "\n";
            slot.pcm = nullptr;
            return false;
        }

        const int prc = snd_pcm_set_params(
            slot.pcm,
            vios_to_alsa_format(desc.format),
            SND_PCM_ACCESS_RW_INTERLEAVED,
            desc.channels,
            desc.sample_rate,
            1,      // allow soft resampling if needed
            40000); // 40 ms target latency
        if (prc < 0) {
            std::cerr << "[alsa] snd_pcm_set_params failed on " << slot.device_name << ": "
                      << snd_strerror(prc) << "\n";
            snd_pcm_close(slot.pcm);
            slot.pcm = nullptr;
            return false;
        }

        if (opts_.verbose) {
            std::cout << "[alsa] configured stream " << desc.stream_id << " (" << desc.node_name
                      << ") -> " << slot.device_name << " @ " << desc.sample_rate << " Hz "
                      << int(desc.channels) << "ch\n";
        }
        return true;
    }

    bool prepare_stream(uint32_t stream_id) override {
        if (stream_id >= slots_.size()) return false;
        bool need_open = false;
        StreamDescriptor saved_desc;
        {
            std::lock_guard<std::mutex> lk(slots_[stream_id]->mtx);
            if (!slots_[stream_id]->pcm && slots_[stream_id]->desc.sample_rate > 0) {
                need_open = true;
                saved_desc = slots_[stream_id]->desc;
            }
        }
        if (need_open && !configure_stream(saved_desc)) return false;
        std::lock_guard<std::mutex> lk(slots_[stream_id]->mtx);
        if (slots_[stream_id]->pcm) {
            snd_pcm_prepare(slots_[stream_id]->pcm);
        }
        return true;
    }

    bool start_stream(uint32_t stream_id) override {
        if (stream_id >= slots_.size()) return false;
        bool need_open = false;
        StreamDescriptor saved_desc;
        {
            std::lock_guard<std::mutex> lk(slots_[stream_id]->mtx);
            if (!slots_[stream_id]->pcm && slots_[stream_id]->desc.sample_rate > 0) {
                need_open = true;
                saved_desc = slots_[stream_id]->desc;
            }
        }
        if (need_open && !configure_stream(saved_desc)) return false;
        if (opts_.verbose) {
            std::cout << "[alsa] START stream " << stream_id << "\n";
        }
        return true;
    }

    bool stop_stream(uint32_t stream_id) override {
        if (stream_id >= slots_.size()) return false;
        std::lock_guard<std::mutex> lk(slots_[stream_id]->mtx);
        if (slots_[stream_id]->pcm) {
            snd_pcm_drop(slots_[stream_id]->pcm);
        }
        return true;
    }

    bool release_stream(uint32_t stream_id) override {
        if (stream_id >= slots_.size()) return false;
        std::lock_guard<std::mutex> lk(slots_[stream_id]->mtx);
        if (slots_[stream_id]->pcm) {
            snd_pcm_close(slots_[stream_id]->pcm);
            slots_[stream_id]->pcm = nullptr;
        }
        return true;
    }

    void submit_playback(const PlaybackPacket& pkt) override {
        uint32_t latency = 0;
        if (pkt.stream_id < slots_.size()) {
            auto& slot = *slots_[pkt.stream_id];
            std::lock_guard<std::mutex> lk(slot.mtx);
            if (slot.pcm && slot.frame_bytes > 0) {
                const snd_pcm_uframes_t total_frames = pkt.pcm_len / slot.frame_bytes;
                snd_pcm_uframes_t written = 0;
                while (written < total_frames) {
                    snd_pcm_sframes_t rc = snd_pcm_writei(
                        slot.pcm,
                        pkt.pcm_data + written * slot.frame_bytes,
                        total_frames - written);
                    if (rc == -EPIPE) {
                        snd_pcm_prepare(slot.pcm);
                        continue;
                    }
                    if (rc < 0) {
                        rc = snd_pcm_recover(slot.pcm, static_cast<int>(rc), 1);
                        if (rc < 0) break;
                        continue;
                    }
                    written += static_cast<snd_pcm_uframes_t>(rc);
                }

                snd_pcm_sframes_t delay = 0;
                if (snd_pcm_delay(slot.pcm, &delay) == 0 && delay > 0) {
                    latency = static_cast<uint32_t>(delay * slot.frame_bytes);
                }
            }
        }

        std::lock_guard<std::mutex> lk(cb_mtx_);
        if (complete_cb_) {
            complete_cb_(pkt.buffer_offset,
                         static_cast<uint32_t>(vios::AudioStatus::VIRTIO_SND_S_OK),
                         latency,
                         pkt.original_len);
        }
    }

    uint32_t read_capture(uint32_t stream_id, uint8_t* data, size_t len) override {
        if (stream_id >= slots_.size()) {
            std::memset(data, 0, len);
            return 0;
        }
        auto& slot = *slots_[stream_id];
        std::lock_guard<std::mutex> lk(slot.mtx);
        if (!slot.pcm || slot.frame_bytes == 0) {
            std::memset(data, 0, len);
            return 0;
        }

        const snd_pcm_uframes_t total_frames = len / slot.frame_bytes;
        snd_pcm_uframes_t read_frames = 0;
        while (read_frames < total_frames) {
            snd_pcm_sframes_t rc = snd_pcm_readi(
                slot.pcm,
                data + read_frames * slot.frame_bytes,
                total_frames - read_frames);
            if (rc == -EPIPE) {
                snd_pcm_prepare(slot.pcm);
                continue;
            }
            if (rc < 0) {
                rc = snd_pcm_recover(slot.pcm, static_cast<int>(rc), 1);
                if (rc < 0) break;
                continue;
            }
            read_frames += static_cast<snd_pcm_uframes_t>(rc);
        }
        const size_t got_bytes = read_frames * slot.frame_bytes;
        if (got_bytes < len) {
            std::memset(data + got_bytes, 0, len - got_bytes);
        }

        snd_pcm_sframes_t delay = 0;
        if (snd_pcm_delay(slot.pcm, &delay) == 0 && delay > 0) {
            return static_cast<uint32_t>(delay * slot.frame_bytes);
        }
        return 0;
    }

    std::string name() const override { return "alsa"; }

private:
    BackendOptions opts_;
    std::mutex cb_mtx_;
    PlaybackCompleteFn complete_cb_;
    std::vector<std::unique_ptr<AlsaSlot>> slots_;
};

}  // namespace

std::unique_ptr<AudioBackend> create_alsa_backend(const BackendOptions& opts) {
    return std::make_unique<AlsaBackend>(opts);
}

}  // namespace neurawin

#endif  // HAVE_ALSA
