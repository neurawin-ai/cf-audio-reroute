// Copyright 2026 NeuraWin Tech AB
// Licensed under the Apache License, Version 2.0

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "audio_backend.h"
#include "vios_protocol.h"

namespace neurawin {

struct ServerConfig {
    std::string socket_path = "/tmp/cf-audio-reroute.sock";
    uint32_t output_streams = 6;       // AAOS BUS00..BUS05
    bool enable_capture_stream = true; // stream_id=0 matches Cuttlefish default layout
    size_t tx_shm_bytes = 1024 * 1024;
    size_t rx_shm_bytes = 256 * 1024;
    bool verbose = false;
};

class ViosServer {
public:
    ViosServer(ServerConfig cfg, std::unique_ptr<AudioBackend> backend);
    ~ViosServer();

    bool run(std::atomic<bool>& stop_flag);

private:
    void init_stream_table();
    void handle_client(int client_fd, std::atomic<bool>& stop_flag);
    bool handle_control_msg(int ctrl_fd);
    bool send_control_reply(int ctrl_fd, vios::AudioStatus status, const void* payload = nullptr, size_t len = 0);

    ServerConfig cfg_;
    std::unique_ptr<AudioBackend> backend_;
    std::vector<StreamDescriptor> streams_;
    std::unique_ptr<std::atomic<uint32_t>[]> stream_period_bytes_;
    std::vector<vios::virtio_snd_pcm_info> pcm_infos_;
    std::vector<vios::virtio_snd_chmap_info> chmap_infos_;
    int listen_fd_ = -1;
};

}  // namespace neurawin
