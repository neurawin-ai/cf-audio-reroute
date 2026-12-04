// Copyright 2026 NeuraWin Tech AB
// Licensed under the Apache License, Version 2.0
//
// Wire-compatible Cuttlefish ViOS v2 (virtio-snd over Unix SOCK_SEQPACKET + memfd)
// protocol definitions matching AOSP 17 device/google/cuttlefish/host/libs/audio_connector/shm_layout.h.

#pragma once

#include <cstddef>
#include <cstdint>

namespace neurawin::vios {

constexpr uint32_t kViosVersion = 2;

enum class AudioCommandType : uint32_t {
    VIRTIO_SND_R_JACK_INFO      = 0x0001,
    VIRTIO_SND_R_JACK_REMAP     = 0x0002,

    VIRTIO_SND_R_PCM_INFO       = 0x0100,
    VIRTIO_SND_R_PCM_SET_PARAMS = 0x0101,
    VIRTIO_SND_R_PCM_PREPARE    = 0x0102,
    VIRTIO_SND_R_PCM_RELEASE    = 0x0103,
    VIRTIO_SND_R_PCM_START      = 0x0104,
    VIRTIO_SND_R_PCM_STOP       = 0x0105,

    VIRTIO_SND_R_CHMAP_INFO     = 0x0200,
};

enum class AudioStatus : uint32_t {
    VIRTIO_SND_S_OK       = 0x8000,
    VIRTIO_SND_S_BAD_MSG  = 0x8001,
    VIRTIO_SND_S_NOT_SUPP = 0x8002,
    VIRTIO_SND_S_IO_ERR   = 0x8003,
};

enum class AudioStreamDirection : uint8_t {
    VIRTIO_SND_D_OUTPUT = 0,
    VIRTIO_SND_D_INPUT  = 1,
};

enum class AudioStreamFormat : uint8_t {
    VIRTIO_SND_PCM_FMT_IMA_ADPCM = 0,
    VIRTIO_SND_PCM_FMT_MU_LAW    = 1,
    VIRTIO_SND_PCM_FMT_A_LAW     = 2,
    VIRTIO_SND_PCM_FMT_S8        = 3,
    VIRTIO_SND_PCM_FMT_U8        = 4,
    VIRTIO_SND_PCM_FMT_S16       = 5,
    VIRTIO_SND_PCM_FMT_U16       = 6,
    VIRTIO_SND_PCM_FMT_S18_3     = 7,
    VIRTIO_SND_PCM_FMT_U18_3     = 8,
    VIRTIO_SND_PCM_FMT_S20_3     = 9,
    VIRTIO_SND_PCM_FMT_U20_3     = 10,
    VIRTIO_SND_PCM_FMT_S24_3     = 11,
    VIRTIO_SND_PCM_FMT_U24_3     = 12,
    VIRTIO_SND_PCM_FMT_S20       = 13,
    VIRTIO_SND_PCM_FMT_U20       = 14,
    VIRTIO_SND_PCM_FMT_S24       = 15,
    VIRTIO_SND_PCM_FMT_U24       = 16,
    VIRTIO_SND_PCM_FMT_S32       = 17,
    VIRTIO_SND_PCM_FMT_U32       = 18,
    VIRTIO_SND_PCM_FMT_FLOAT     = 19,
    VIRTIO_SND_PCM_FMT_FLOAT64   = 20,
};

enum class AudioStreamRate : uint8_t {
    VIRTIO_SND_PCM_RATE_5512   = 0,
    VIRTIO_SND_PCM_RATE_8000   = 1,
    VIRTIO_SND_PCM_RATE_11025  = 2,
    VIRTIO_SND_PCM_RATE_16000  = 3,
    VIRTIO_SND_PCM_RATE_22050  = 4,
    VIRTIO_SND_PCM_RATE_32000  = 5,
    VIRTIO_SND_PCM_RATE_44100  = 6,
    VIRTIO_SND_PCM_RATE_48000  = 7,
    VIRTIO_SND_PCM_RATE_64000  = 8,
    VIRTIO_SND_PCM_RATE_88200  = 9,
    VIRTIO_SND_PCM_RATE_96000  = 10,
    VIRTIO_SND_PCM_RATE_176400 = 11,
    VIRTIO_SND_PCM_RATE_192000 = 12,
    VIRTIO_SND_PCM_RATE_384000 = 13,
};

enum class AudioChannelMap : uint8_t {
    VIRTIO_SND_CHMAP_NONE = 0,
    VIRTIO_SND_CHMAP_NA   = 1,
    VIRTIO_SND_CHMAP_MONO = 2,
    VIRTIO_SND_CHMAP_FL   = 3,
    VIRTIO_SND_CHMAP_FR   = 4,
    VIRTIO_SND_CHMAP_RL   = 5,
    VIRTIO_SND_CHMAP_RR   = 6,
    VIRTIO_SND_CHMAP_FC   = 7,
    VIRTIO_SND_CHMAP_LFE  = 8,
};

// All target hosts (ARM64 / x86_64 Linux) are little-endian.
struct virtio_snd_hdr {
    uint32_t code;
};

struct virtio_snd_query_info {
    virtio_snd_hdr hdr;
    uint32_t start_id;
    uint32_t count;
    uint32_t size;
};

struct virtio_snd_info {
    uint32_t hda_fn_nid;
};

struct virtio_snd_jack_info {
    virtio_snd_info hdr;
    uint32_t features;
    uint32_t hda_reg_defconf;
    uint32_t hda_reg_caps;
    uint8_t connected;
    uint8_t padding[7];
};

constexpr uint8_t kChmapMaxSize = 18;
struct virtio_snd_chmap_info {
    virtio_snd_info hdr;
    uint8_t direction;
    uint8_t channels;
    uint8_t positions[kChmapMaxSize];
};

struct virtio_snd_pcm_info {
    virtio_snd_info hdr;
    uint32_t features;
    uint64_t formats;
    uint64_t rates;
    uint8_t direction;
    uint8_t channels_min;
    uint8_t channels_max;
    uint8_t padding[5];
};

struct virtio_snd_pcm_hdr {
    virtio_snd_hdr hdr;
    uint32_t stream_id;
};

struct virtio_snd_pcm_set_params {
    virtio_snd_pcm_hdr hdr;
    uint32_t buffer_bytes;
    uint32_t period_bytes;
    uint32_t features;
    uint8_t channels;
    uint8_t format;
    uint8_t rate;
    uint8_t padding;
};

struct virtio_snd_pcm_xfer {
    uint32_t stream_id;
};

struct virtio_snd_pcm_status {
    uint32_t status;
    uint32_t latency_bytes;
};

struct VioSConfig {
    uint32_t version;
    uint32_t jacks;
    uint32_t streams;
    uint32_t chmaps;
};

struct IoTransferMsg {
    virtio_snd_pcm_xfer io_xfer;
    uint32_t buffer_offset;
    uint32_t buffer_len;
};

struct IoStatusMsg {
    virtio_snd_pcm_status status;
    uint32_t buffer_offset;
    uint32_t consumed_length;
};

static_assert(sizeof(virtio_snd_query_info) == 16);
static_assert(sizeof(virtio_snd_jack_info) == 24);
static_assert(sizeof(virtio_snd_chmap_info) == 24);
static_assert(sizeof(virtio_snd_pcm_info) == 32);
static_assert(sizeof(virtio_snd_pcm_set_params) == 24);
static_assert(sizeof(virtio_snd_pcm_hdr) == 8);
static_assert(sizeof(VioSConfig) == 16);
static_assert(sizeof(IoTransferMsg) == 12);
static_assert(sizeof(IoStatusMsg) == 16);

inline uint32_t rate_to_hz(uint8_t rate) {
    switch (static_cast<AudioStreamRate>(rate)) {
        case AudioStreamRate::VIRTIO_SND_PCM_RATE_5512:   return 5512;
        case AudioStreamRate::VIRTIO_SND_PCM_RATE_8000:   return 8000;
        case AudioStreamRate::VIRTIO_SND_PCM_RATE_11025:  return 11025;
        case AudioStreamRate::VIRTIO_SND_PCM_RATE_16000:  return 16000;
        case AudioStreamRate::VIRTIO_SND_PCM_RATE_22050:  return 22050;
        case AudioStreamRate::VIRTIO_SND_PCM_RATE_32000:  return 32000;
        case AudioStreamRate::VIRTIO_SND_PCM_RATE_44100:  return 44100;
        case AudioStreamRate::VIRTIO_SND_PCM_RATE_48000:  return 48000;
        case AudioStreamRate::VIRTIO_SND_PCM_RATE_64000:  return 64000;
        case AudioStreamRate::VIRTIO_SND_PCM_RATE_88200:  return 88200;
        case AudioStreamRate::VIRTIO_SND_PCM_RATE_96000:  return 96000;
        case AudioStreamRate::VIRTIO_SND_PCM_RATE_176400: return 176400;
        case AudioStreamRate::VIRTIO_SND_PCM_RATE_192000: return 192000;
        case AudioStreamRate::VIRTIO_SND_PCM_RATE_384000: return 384000;
        default: return 0;
    }
}

inline uint32_t format_bytes_per_sample(uint8_t fmt) {
    switch (static_cast<AudioStreamFormat>(fmt)) {
        case AudioStreamFormat::VIRTIO_SND_PCM_FMT_S8:
        case AudioStreamFormat::VIRTIO_SND_PCM_FMT_U8:
            return 1;
        case AudioStreamFormat::VIRTIO_SND_PCM_FMT_S16:
        case AudioStreamFormat::VIRTIO_SND_PCM_FMT_U16:
            return 2;
        case AudioStreamFormat::VIRTIO_SND_PCM_FMT_S24:
        case AudioStreamFormat::VIRTIO_SND_PCM_FMT_U24:
        case AudioStreamFormat::VIRTIO_SND_PCM_FMT_S32:
        case AudioStreamFormat::VIRTIO_SND_PCM_FMT_U32:
        case AudioStreamFormat::VIRTIO_SND_PCM_FMT_FLOAT:
            return 4;
        default:
            return 0;
    }
}

}  // namespace neurawin::vios
