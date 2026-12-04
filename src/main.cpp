// Copyright 2026 NeuraWin Tech AB
// Licensed under the Apache License, Version 2.0

#include "audio_backend.h"
#include "vios_server.h"

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <string>

namespace {

std::atomic<bool> g_stop{false};

void handle_signal(int) {
    g_stop.store(true);
}

void print_usage(const char* prog) {
    std::cout << "Usage: " << prog << " [options]\n"
              << "  --socket <path>        Unix SEQPACKET socket path (default: /tmp/cf-audio-reroute.sock)\n"
              << "  --backend <name>       Audio backend: pipewire | alsa | null (default: auto)\n"
              << "  --output-streams <N>   Number of AAOS playback buses (default: 6 -> BUS00..BUS05)\n"
              << "  --target-sink <node>       PipeWire playback target.object (e.g. B&W MM-1 sink)\n"
              << "  --target-source <node>     PipeWire capture target.object (e.g. USB microphone)\n"
              << "  --alsa-device <dev>        ALSA playback device when --backend alsa (default: default)\n"
              << "  --alsa-capture-device <d>  ALSA capture device (defaults to --alsa-device)\n"
              << "  --alsa-loopback            Route each playback bus i to hw:Loopback,0,<i> (snd-aloop)\n"
              << "  -v, --verbose          Verbose stream lifecycle & transfer logs\n"
              << "  -h, --help             Show this help\n";
}

}  // namespace

int main(int argc, char** argv) {
    neurawin::ServerConfig srv_cfg;
    neurawin::BackendOptions back_opts;
    std::string backend_name = "auto";

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto need_val = [&](const char* flag) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << flag << "\n";
                std::exit(2);
            }
            return argv[++i];
        };

        if (arg == "--socket") {
            srv_cfg.socket_path = need_val("--socket");
        } else if (arg == "--backend") {
            backend_name = need_val("--backend");
        } else if (arg == "--output-streams") {
            srv_cfg.output_streams = static_cast<uint32_t>(std::stoul(need_val("--output-streams")));
        } else if (arg == "--target-sink") {
            back_opts.pipewire_target_sink = need_val("--target-sink");
        } else if (arg == "--target-source") {
            back_opts.pipewire_target_source = need_val("--target-source");
        } else if (arg == "--alsa-device") {
            back_opts.alsa_device = need_val("--alsa-device");
        } else if (arg == "--alsa-capture-device") {
            back_opts.alsa_capture_device = need_val("--alsa-capture-device");
        } else if (arg == "--alsa-loopback") {
            back_opts.alsa_per_bus_loopback = true;
        } else if (arg == "-v" || arg == "--verbose") {
            srv_cfg.verbose = true;
            back_opts.verbose = true;
        } else if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        } else {
            std::cerr << "Unknown option: " << arg << "\n";
            print_usage(argv[0]);
            return 2;
        }
    }

    if (backend_name == "auto") {
#ifdef HAVE_PIPEWIRE
        backend_name = "pipewire";
#elif defined(HAVE_ALSA)
        backend_name = "alsa";
#else
        backend_name = "null";
#endif
    }

    std::unique_ptr<neurawin::AudioBackend> backend;
    if (backend_name == "pipewire") {
#ifdef HAVE_PIPEWIRE
        backend = neurawin::create_pipewire_backend(back_opts);
#else
        std::cerr << "ERROR: Built without PipeWire support (install libpipewire-0.3-dev and rebuild).\n";
        return 1;
#endif
    } else if (backend_name == "alsa") {
#ifdef HAVE_ALSA
        backend = neurawin::create_alsa_backend(back_opts);
#else
        std::cerr << "ERROR: Built without ALSA support (install libasound2-dev and rebuild).\n";
        return 1;
#endif
    } else if (backend_name == "null") {
        backend = neurawin::create_null_backend(back_opts);
    } else {
        std::cerr << "Unknown backend: " << backend_name << "\n";
        return 2;
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);
    std::signal(SIGPIPE, SIG_IGN);

    neurawin::ViosServer server(srv_cfg, std::move(backend));
    return server.run(g_stop) ? 0 : 1;
}
