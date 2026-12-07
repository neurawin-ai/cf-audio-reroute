// Copyright 2026 NeuraWin Tech AB, Peter Winzell
// Licensed under the Apache License, Version 2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "vios_protocol.h"

namespace neurawin {

struct StreamDescriptor {
    uint32_t stream_id = 0;
    uint32_t hda_fn_nid = 0;
    vios::AudioStreamDirection direction = vios::AudioStreamDirection::VIRTIO_SND_D_OUTPUT;
    std::string node_name;
    uint32_t sample_rate = 48000;
    uint8_t channels = 2;
    uint8_t format = static_cast<uint8_t>(vios::AudioStreamFormat::VIRTIO_SND_PCM_FMT_S16);
    uint32_t buffer_bytes = 3840;
    uint32_t period_bytes = 1920;
};

struct PlaybackPacket {
    uint32_t stream_id = 0;
    uint32_t buffer_offset = 0;   // ViOS tx_shm offset (echoed in IoStatusMsg)
    uint32_t original_len = 0;    // ViOS consumed_length (echoed in IoStatusMsg)
    const uint8_t* pcm_data = nullptr;
    size_t pcm_len = 0;           // May differ from original_len after crosvm 4B repair
};

// Invoked by the backend once a submitted playback packet has been consumed by the
// host audio sink (or flushed on STOP/RELEASE). Must be safe to call from any non-RT thread.
using PlaybackCompleteFn = std::function<void(
    uint32_t buffer_offset,
    uint32_t status,
    uint32_t latency_bytes,
    uint32_t consumed_length)>;

class AudioBackend {
public:
    virtual ~AudioBackend() = default;

    virtual bool init(uint32_t num_streams) = 0;
    virtual void set_playback_complete_cb(PlaybackCompleteFn cb) = 0;
    virtual bool configure_stream(const StreamDescriptor& desc) = 0;
    virtual bool prepare_stream(uint32_t stream_id) = 0;
    virtual bool start_stream(uint32_t stream_id) = 0;
    virtual bool stop_stream(uint32_t stream_id) = 0;
    virtual bool release_stream(uint32_t stream_id) = 0;

    // Enqueue guest playback PCM for stream_id. Backend MUST eventually invoke the
    // registered PlaybackCompleteFn for every submitted packet (including on STOP/RELEASE).
    virtual void submit_playback(const PlaybackPacket& pkt) = 0;

    // Fill host capture PCM for stream_id. Returns latency estimate in bytes.
    virtual uint32_t read_capture(uint32_t stream_id, uint8_t* data, size_t len) = 0;

    virtual std::string name() const = 0;
};

struct BackendOptions {
    std::string pipewire_target_sink;    // Optional PipeWire playback target.object (e.g. USB DAC)
    std::string pipewire_target_source;  // Optional PipeWire capture target.object (e.g. USB mic)
    std::string alsa_device = "default";
    std::string alsa_capture_device;     // Optional ALSA capture device (defaults to alsa_device)
    bool alsa_per_bus_loopback = false;  // If true, routes playback bus i -> hw:Loopback,0,<i>
    bool verbose = false;
};

std::unique_ptr<AudioBackend> create_null_backend(const BackendOptions& opts);

#ifdef HAVE_PIPEWIRE
std::unique_ptr<AudioBackend> create_pipewire_backend(const BackendOptions& opts);
#endif

#ifdef HAVE_ALSA
std::unique_ptr<AudioBackend> create_alsa_backend(const BackendOptions& opts);
#endif

}  // namespace neurawin
