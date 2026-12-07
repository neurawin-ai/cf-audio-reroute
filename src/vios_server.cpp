// Copyright 2026 NeuraWin Tech AB
// Licensed under the Apache License, Version 2.0
//
// Standalone Cuttlefish ViOS v2 server speaking directly with crosvm (--sound=<sock>).

#include "vios_server.h"

#include <fcntl.h>
#include <poll.h>
#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#endif
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <mutex>
#include <thread>

namespace neurawin {
namespace {

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

#ifdef SOCK_CLOEXEC
constexpr int kSeqPacketType = SOCK_SEQPACKET | SOCK_CLOEXEC;
#else
constexpr int kSeqPacketType = SOCK_SEQPACKET;
#endif

class NullBackend final : public AudioBackend {
public:
    explicit NullBackend(const BackendOptions& opts) : verbose_(opts.verbose) {}

    bool init(uint32_t num_streams) override {
        std::lock_guard<std::mutex> lk(mtx_);
        rates_.assign(num_streams, 48000 * 4);
        return true;
    }

    void set_playback_complete_cb(PlaybackCompleteFn cb) override {
        std::lock_guard<std::mutex> lk(cb_mtx_);
        complete_cb_ = std::move(cb);
    }

    bool configure_stream(const StreamDescriptor& desc) override {
        std::lock_guard<std::mutex> lk(mtx_);
        if (desc.stream_id >= rates_.size()) return false;
        const uint32_t bps = std::max<uint32_t>(1, vios::format_bytes_per_sample(desc.format));
        rates_[desc.stream_id] = desc.sample_rate * desc.channels * bps;
        return true;
    }

    bool prepare_stream(uint32_t) override { return true; }

    bool start_stream(uint32_t id) override {
        if (verbose_) std::cout << "[null] START stream " << id << "\n";
        return true;
    }

    bool stop_stream(uint32_t id) override {
        if (verbose_) std::cout << "[null] STOP stream " << id << "\n";
        return true;
    }

    bool release_stream(uint32_t) override { return true; }

    void submit_playback(const PlaybackPacket& pkt) override {
        uint32_t rate = 0;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (pkt.stream_id < rates_.size()) rate = rates_[pkt.stream_id];
        }
        if (rate > 0) {
            const auto us = (pkt.pcm_len * 1000000ULL) / rate;
            std::this_thread::sleep_for(std::chrono::microseconds(us));
        }
        PlaybackCompleteFn cb;
        {
            std::lock_guard<std::mutex> lk(cb_mtx_);
            cb = complete_cb_;
        }
        if (cb) {
            cb(pkt.buffer_offset,
               static_cast<uint32_t>(vios::AudioStatus::VIRTIO_SND_S_OK),
               0,
               pkt.original_len);
        }
    }

    uint32_t read_capture(uint32_t id, uint8_t* data, size_t len) override {
        std::memset(data, 0, len);
        uint32_t rate = 0;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (id < rates_.size()) rate = rates_[id];
        }
        if (rate > 0) {
            const auto us = (len * 1000000ULL) / rate;
            std::this_thread::sleep_for(std::chrono::microseconds(us));
        }
        return 0;
    }

    std::string name() const override { return "null"; }

private:
    bool verbose_ = false;
    std::mutex mtx_;
    std::mutex cb_mtx_;
    PlaybackCompleteFn complete_cb_;
    std::vector<uint32_t> rates_;
};

void try_set_rt_priority(int prio) {
#ifdef __linux__
    sched_param sp{};
    sp.sched_priority = prio;
    (void)pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
#else
    (void)prio;
#endif
}

int create_memfd_shm(const char* name, size_t len, void** mapped_out) {
#ifdef __linux__
    int fd = static_cast<int>(syscall(SYS_memfd_create, name, MFD_CLOEXEC));
#else
    (void)name;
    char tmpl[] = "/tmp/cf_audio_shm_XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd >= 0) unlink(tmpl);
#endif
    if (fd < 0) return -1;
    if (ftruncate(fd, static_cast<off_t>(len)) < 0) {
        close(fd);
        return -1;
    }
    void* ptr = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        close(fd);
        return -1;
    }
    std::memset(ptr, 0, len);
    *mapped_out = ptr;
    return fd;
}

bool send_welcome_with_fds(int client_fd, const vios::VioSConfig& cfg, const int fds[5]) {
    iovec iov{};
    iov.iov_base = const_cast<vios::VioSConfig*>(&cfg);
    iov.iov_len = sizeof(cfg);

    alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * 5)]{};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int) * 5);
    std::memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * 5);

    const ssize_t sent = sendmsg(client_fd, &msg, kSendFlags);
    return sent == static_cast<ssize_t>(sizeof(cfg));
}

bool send_io_status(int sock_fd, uint32_t offset, uint32_t status, uint32_t latency_bytes, uint32_t consumed) {
    vios::IoStatusMsg msg{};
    msg.status.status = status;
    msg.status.latency_bytes = latency_bytes;
    msg.buffer_offset = offset;
    msg.consumed_length = consumed;
    const ssize_t sent = send(sock_fd, &msg, sizeof(msg), kSendFlags);
    return sent == static_cast<ssize_t>(sizeof(msg));
}

std::string default_bus_node_name(uint32_t bus_idx) {
    static const std::array<const char*, 6> kNames = {
        "cf-bus00-media",
        "cf-bus01-nav",
        "cf-bus02-notif",
        "cf-bus03-phone",
        "cf-bus04-assistant",
        "cf-bus05-system",
    };
    if (bus_idx < kNames.size()) return kNames[bus_idx];
    return "cf-bus" + std::to_string(bus_idx);
}

uint64_t supported_formats_mask() {
    using F = vios::AudioStreamFormat;
    return (1ULL << static_cast<uint8_t>(F::VIRTIO_SND_PCM_FMT_S8)) |
           (1ULL << static_cast<uint8_t>(F::VIRTIO_SND_PCM_FMT_S16)) |
           (1ULL << static_cast<uint8_t>(F::VIRTIO_SND_PCM_FMT_S24)) |
           (1ULL << static_cast<uint8_t>(F::VIRTIO_SND_PCM_FMT_S32)) |
           (1ULL << static_cast<uint8_t>(F::VIRTIO_SND_PCM_FMT_FLOAT));
}

uint64_t supported_rates_mask() {
    using R = vios::AudioStreamRate;
    return (1ULL << static_cast<uint8_t>(R::VIRTIO_SND_PCM_RATE_5512)) |
           (1ULL << static_cast<uint8_t>(R::VIRTIO_SND_PCM_RATE_8000)) |
           (1ULL << static_cast<uint8_t>(R::VIRTIO_SND_PCM_RATE_11025)) |
           (1ULL << static_cast<uint8_t>(R::VIRTIO_SND_PCM_RATE_16000)) |
           (1ULL << static_cast<uint8_t>(R::VIRTIO_SND_PCM_RATE_22050)) |
           (1ULL << static_cast<uint8_t>(R::VIRTIO_SND_PCM_RATE_32000)) |
           (1ULL << static_cast<uint8_t>(R::VIRTIO_SND_PCM_RATE_44100)) |
           (1ULL << static_cast<uint8_t>(R::VIRTIO_SND_PCM_RATE_48000)) |
           (1ULL << static_cast<uint8_t>(R::VIRTIO_SND_PCM_RATE_64000)) |
           (1ULL << static_cast<uint8_t>(R::VIRTIO_SND_PCM_RATE_88200)) |
           (1ULL << static_cast<uint8_t>(R::VIRTIO_SND_PCM_RATE_96000)) |
           (1ULL << static_cast<uint8_t>(R::VIRTIO_SND_PCM_RATE_176400)) |
           (1ULL << static_cast<uint8_t>(R::VIRTIO_SND_PCM_RATE_192000));
}

}  // namespace

std::unique_ptr<AudioBackend> create_null_backend(const BackendOptions& opts) {
    return std::make_unique<NullBackend>(opts);
}

ViosServer::ViosServer(ServerConfig cfg, std::unique_ptr<AudioBackend> backend)
    : cfg_(std::move(cfg)), backend_(std::move(backend)) {
    init_stream_table();
}

ViosServer::~ViosServer() {
    if (listen_fd_ >= 0) {
        close(listen_fd_);
        unlink(cfg_.socket_path.c_str());
    }
}

void ViosServer::init_stream_table() {
    streams_.clear();
    pcm_infos_.clear();
    chmap_infos_.clear();

    uint32_t next_id = 0;
    // Match Cuttlefish webrtc/main.cpp default stream layout:
    //   stream_id 0        -> Capture (stereo, hda_fn_nid=0)
    //   stream_id 1..N     -> Playback BUS00..BUS0(N-1) (stereo, hda_fn_nid=0..N-1)
    auto add_stream = [&](vios::AudioStreamDirection dir, uint32_t nid, const std::string& name) {
        StreamDescriptor sd;
        sd.stream_id = next_id++;
        sd.hda_fn_nid = nid;
        sd.direction = dir;
        sd.node_name = name;
        streams_.push_back(sd);

        vios::virtio_snd_pcm_info pi{};
        pi.hdr.hda_fn_nid = nid;
        pi.features = 0;
        pi.formats = supported_formats_mask();
        pi.rates = supported_rates_mask();
        pi.direction = static_cast<uint8_t>(dir);
        pi.channels_min = 1;
        pi.channels_max = 2;
        pcm_infos_.push_back(pi);

        vios::virtio_snd_chmap_info ci{};
        ci.hdr.hda_fn_nid = nid;
        ci.direction = static_cast<uint8_t>(dir);
        ci.channels = 2;
        ci.positions[0] = static_cast<uint8_t>(vios::AudioChannelMap::VIRTIO_SND_CHMAP_FL);
        ci.positions[1] = static_cast<uint8_t>(vios::AudioChannelMap::VIRTIO_SND_CHMAP_FR);
        chmap_infos_.push_back(ci);
    };

    if (cfg_.enable_capture_stream) {
        add_stream(vios::AudioStreamDirection::VIRTIO_SND_D_INPUT, 0, "cf-mic-in");
    }
    for (uint32_t i = 0; i < cfg_.output_streams; ++i) {
        add_stream(vios::AudioStreamDirection::VIRTIO_SND_D_OUTPUT, i, default_bus_node_name(i));
    }

    stream_period_bytes_ = std::make_unique<std::atomic<uint32_t>[]>(streams_.size());
    for (size_t i = 0; i < streams_.size(); ++i) {
        stream_period_bytes_[i].store(streams_[i].period_bytes, std::memory_order_relaxed);
    }
}

bool ViosServer::run(std::atomic<bool>& stop_flag) {
    if (!backend_->init(static_cast<uint32_t>(streams_.size()))) {
        std::cerr << "[vios] backend init failed (" << backend_->name() << ")\n";
        return false;
    }

    unlink(cfg_.socket_path.c_str());
    listen_fd_ = socket(AF_UNIX, kSeqPacketType, 0);
    if (listen_fd_ < 0) {
        std::perror("[vios] socket(AF_UNIX, SOCK_SEQPACKET)");
        return false;
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (cfg_.socket_path.size() >= sizeof(addr.sun_path)) {
        std::cerr << "[vios] socket path too long: " << cfg_.socket_path << "\n";
        return false;
    }
    std::strncpy(addr.sun_path, cfg_.socket_path.c_str(), sizeof(addr.sun_path) - 1);

    if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::perror("[vios] bind");
        return false;
    }
    chmod(cfg_.socket_path.c_str(), 0666);

    if (listen(listen_fd_, 4) < 0) {
        std::perror("[vios] listen");
        return false;
    }

    std::cout << "[cf-audio-reroute] listening on " << cfg_.socket_path
              << " | backend=" << backend_->name()
              << " | streams=" << streams_.size()
              << " (1 capture + " << cfg_.output_streams << " AAOS playback buses)\n"
              << std::flush;

    while (!stop_flag.load()) {
        pollfd pfd{};
        pfd.fd = listen_fd_;
        pfd.events = POLLIN;
        const int pr = poll(&pfd, 1, 250);
        if (pr <= 0) continue;

        const int client_fd = accept(listen_fd_, nullptr, nullptr);
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            std::perror("[vios] accept");
            continue;
        }
        std::cout << "[vios] crosvm client connected\n" << std::flush;
        handle_client(client_fd, stop_flag);
        close(client_fd);
        std::cout << "[vios] crosvm client disconnected — ready for next boot\n" << std::flush;
    }

    return true;
}

void ViosServer::handle_client(int client_fd, std::atomic<bool>& stop_flag) {
    int ev_pair[2] = {-1, -1};
    int tx_pair[2] = {-1, -1};
    int rx_pair[2] = {-1, -1};
    void* tx_shm = nullptr;
    void* rx_shm = nullptr;
    int tx_shm_fd = -1;
    int rx_shm_fd = -1;

    auto cleanup = [&]() {
        for (int fd : {ev_pair[0], ev_pair[1], tx_pair[0], tx_pair[1], rx_pair[0], rx_pair[1], tx_shm_fd, rx_shm_fd}) {
            if (fd >= 0) close(fd);
        }
        if (tx_shm) munmap(tx_shm, cfg_.tx_shm_bytes);
        if (rx_shm) munmap(rx_shm, cfg_.rx_shm_bytes);
    };

    if (socketpair(AF_UNIX, kSeqPacketType, 0, ev_pair) < 0 ||
        socketpair(AF_UNIX, kSeqPacketType, 0, tx_pair) < 0 ||
        socketpair(AF_UNIX, kSeqPacketType, 0, rx_pair) < 0) {
        std::perror("[vios] socketpair");
        cleanup();
        return;
    }

    tx_shm_fd = create_memfd_shm("cf_reroute_tx_shm", cfg_.tx_shm_bytes, &tx_shm);
    rx_shm_fd = create_memfd_shm("cf_reroute_rx_shm", cfg_.rx_shm_bytes, &rx_shm);
    if (tx_shm_fd < 0 || rx_shm_fd < 0) {
        std::perror("[vios] create_memfd_shm");
        cleanup();
        return;
    }

    const vios::VioSConfig welcome{
        vios::kViosVersion,
        0,
        static_cast<uint32_t>(streams_.size()),
        static_cast<uint32_t>(chmap_infos_.size()),
    };
    const int send_fds[5] = {ev_pair[1], tx_pair[1], rx_pair[1], tx_shm_fd, rx_shm_fd};
    if (!send_welcome_with_fds(client_fd, welcome, send_fds)) {
        std::perror("[vios] send_welcome_with_fds");
        cleanup();
        return;
    }

    // Close peer ends now that crosvm holds them
    close(ev_pair[1]); ev_pair[1] = -1;
    close(tx_pair[1]); tx_pair[1] = -1;
    close(rx_pair[1]); rx_pair[1] = -1;

    std::atomic<bool> conn_alive{true};
    std::mutex tx_send_mtx;

    auto send_tx_status = [&](uint32_t offset, uint32_t status, uint32_t latency, uint32_t consumed) {
        if (!conn_alive.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lk(tx_send_mtx);
        if (!conn_alive.load(std::memory_order_acquire)) return;
        if (!send_io_status(tx_pair[0], offset, status, latency, consumed)) {
            conn_alive.store(false, std::memory_order_release);
        }
    };

    backend_->set_playback_complete_cb(send_tx_status);

    // TX playback ingress thread (non-blocking: feeds each stream's staging pre-buffer)
    std::thread tx_thread([&]() {
        try_set_rt_priority(15);
        uint64_t total_pkts = 0;
        bool logged_crosvm_4b_fix = false;
        std::vector<uint8_t> tx_repair_buf;
        while (conn_alive.load(std::memory_order_acquire) && !stop_flag.load()) {
            pollfd pfd{tx_pair[0], POLLIN, 0};
            if (poll(&pfd, 1, 200) <= 0) continue;

            vios::IoTransferMsg msg{};
            const ssize_t n = recv(tx_pair[0], &msg, sizeof(msg), MSG_TRUNC);
            if (n <= 0) {
                conn_alive.store(false, std::memory_order_release);
                break;
            }
            if (n < static_cast<ssize_t>(sizeof(msg))) continue;

            const uint32_t sid = msg.io_xfer.stream_id;
            if (sid >= streams_.size() || msg.buffer_offset + msg.buffer_len > cfg_.tx_shm_bytes) {
                send_tx_status(msg.buffer_offset,
                               static_cast<uint32_t>(vios::AudioStatus::VIRTIO_SND_S_IO_ERR),
                               0, 0);
                continue;
            }

            const uint8_t* pcm_ptr = static_cast<const uint8_t*>(tx_shm) + msg.buffer_offset;
            size_t pcm_len = msg.buffer_len;

            // Work around upstream crosvm vios_backend double-consume bug
            // (worker.rs read_obj + streams.rs reader.consume(4) drops the first 4 bytes
            // of every TX period, turning 4096B into 4092B = -977 ppm rate deficit).
            // Automatically becomes a zero-overhead no-op on patched crosvm builds.
            constexpr size_t kXferHdrBytes = sizeof(vios::virtio_snd_pcm_xfer);
            const uint32_t expected_period = stream_period_bytes_[sid].load(std::memory_order_acquire);
            if (expected_period > kXferHdrBytes &&
                msg.buffer_len + kXferHdrBytes == expected_period &&
                msg.buffer_len >= kXferHdrBytes) {
                if (!logged_crosvm_4b_fix) {
                    logged_crosvm_4b_fix = true;
                    std::cout << "[vios-tx] detected crosvm 4B double-consume (" << msg.buffer_len
                              << "B vs period=" << expected_period
                              << "B) — restoring missing first frame per period\n"
                              << std::flush;
                }
                tx_repair_buf.resize(expected_period);
                std::memcpy(tx_repair_buf.data(), pcm_ptr, kXferHdrBytes);
                std::memcpy(tx_repair_buf.data() + kXferHdrBytes, pcm_ptr, msg.buffer_len);
                pcm_ptr = tx_repair_buf.data();
                pcm_len = tx_repair_buf.size();
            }

            PlaybackPacket pkt{};
            pkt.stream_id = sid;
            pkt.buffer_offset = msg.buffer_offset;
            pkt.original_len = msg.buffer_len;
            pkt.pcm_data = pcm_ptr;
            pkt.pcm_len = pcm_len;
            backend_->submit_playback(pkt);

            if (cfg_.verbose && (++total_pkts == 1 || (total_pkts % 500) == 0)) {
                bool nonzero = false;
                for (size_t i = 0; i < pcm_len; ++i) {
                    if (pcm_ptr[i] != 0) { nonzero = true; break; }
                }
                std::cout << "[vios-tx] stream=" << sid << " pkts=" << total_pkts
                          << " len=" << msg.buffer_len << "B pcm=" << (nonzero ? "audio" : "silence") << "\n";
            }
        }
    });

    // RX capture thread (host mic/silence -> guest)
    std::thread rx_thread([&]() {
        try_set_rt_priority(15);
        while (conn_alive.load(std::memory_order_acquire) && !stop_flag.load()) {
            pollfd pfd{rx_pair[0], POLLIN, 0};
            if (poll(&pfd, 1, 200) <= 0) continue;

            vios::IoTransferMsg msg{};
            const ssize_t n = recv(rx_pair[0], &msg, sizeof(msg), MSG_TRUNC);
            if (n <= 0) {
                conn_alive.store(false, std::memory_order_release);
                break;
            }
            if (n < static_cast<ssize_t>(sizeof(msg))) continue;

            const uint32_t sid = msg.io_xfer.stream_id;
            if (msg.buffer_offset + msg.buffer_len > cfg_.rx_shm_bytes) {
                send_io_status(rx_pair[0], msg.buffer_offset,
                               static_cast<uint32_t>(vios::AudioStatus::VIRTIO_SND_S_IO_ERR), 0, 0);
                continue;
            }

            uint8_t* pcm_ptr = static_cast<uint8_t*>(rx_shm) + msg.buffer_offset;
            const uint32_t latency = backend_->read_capture(sid, pcm_ptr, msg.buffer_len);
            if (!send_io_status(rx_pair[0], msg.buffer_offset,
                                static_cast<uint32_t>(vios::AudioStatus::VIRTIO_SND_S_OK),
                                latency, msg.buffer_len)) {
                conn_alive.store(false, std::memory_order_release);
                break;
            }
        }
    });

    // Control loop runs on the accept thread
    while (conn_alive.load(std::memory_order_acquire) && !stop_flag.load()) {
        pollfd pfd{client_fd, POLLIN, 0};
        const int pr = poll(&pfd, 1, 200);
        if (pr <= 0) continue;
        if (!handle_control_msg(client_fd)) {
            conn_alive.store(false, std::memory_order_release);
            break;
        }
    }

    conn_alive.store(false, std::memory_order_release);
    shutdown(tx_pair[0], SHUT_RDWR);
    shutdown(rx_pair[0], SHUT_RDWR);
    for (const auto& s : streams_) {
        backend_->release_stream(s.stream_id);
    }
    if (tx_thread.joinable()) tx_thread.join();
    if (rx_thread.joinable()) rx_thread.join();
    backend_->set_playback_complete_cb(nullptr);
    cleanup();
}

bool ViosServer::handle_control_msg(int ctrl_fd) {
    uint64_t buf[4]{};
    const ssize_t n = recv(ctrl_fd, buf, sizeof(buf), MSG_TRUNC);
    if (n <= 0) return false;
    if (n < static_cast<ssize_t>(sizeof(vios::virtio_snd_hdr))) return false;

    const auto* hdr = reinterpret_cast<const vios::virtio_snd_hdr*>(buf);
    const auto code = static_cast<vios::AudioCommandType>(hdr->code);

    switch (code) {
        case vios::AudioCommandType::VIRTIO_SND_R_JACK_INFO: {
            return send_control_reply(ctrl_fd, vios::AudioStatus::VIRTIO_SND_S_OK);
        }
        case vios::AudioCommandType::VIRTIO_SND_R_PCM_INFO: {
            if (n < static_cast<ssize_t>(sizeof(vios::virtio_snd_query_info))) return false;
            const auto* q = reinterpret_cast<const vios::virtio_snd_query_info*>(buf);
            if (q->start_id >= pcm_infos_.size() || q->start_id + q->count > pcm_infos_.size()) {
                return send_control_reply(ctrl_fd, vios::AudioStatus::VIRTIO_SND_S_BAD_MSG);
            }
            return send_control_reply(ctrl_fd, vios::AudioStatus::VIRTIO_SND_S_OK,
                                      &pcm_infos_[q->start_id],
                                      q->count * sizeof(vios::virtio_snd_pcm_info));
        }
        case vios::AudioCommandType::VIRTIO_SND_R_CHMAP_INFO: {
            if (n < static_cast<ssize_t>(sizeof(vios::virtio_snd_query_info))) return false;
            const auto* q = reinterpret_cast<const vios::virtio_snd_query_info*>(buf);
            if (q->start_id >= chmap_infos_.size() || q->start_id + q->count > chmap_infos_.size()) {
                return send_control_reply(ctrl_fd, vios::AudioStatus::VIRTIO_SND_S_BAD_MSG);
            }
            return send_control_reply(ctrl_fd, vios::AudioStatus::VIRTIO_SND_S_OK,
                                      &chmap_infos_[q->start_id],
                                      q->count * sizeof(vios::virtio_snd_chmap_info));
        }
        case vios::AudioCommandType::VIRTIO_SND_R_PCM_SET_PARAMS: {
            if (n < static_cast<ssize_t>(sizeof(vios::virtio_snd_pcm_set_params))) return false;
            const auto* p = reinterpret_cast<const vios::virtio_snd_pcm_set_params*>(buf);
            const uint32_t sid = p->hdr.stream_id;
            const uint32_t hz = vios::rate_to_hz(p->rate);
            const uint32_t bps = vios::format_bytes_per_sample(p->format);
            if (sid >= streams_.size() || hz == 0 || bps == 0 || p->channels == 0 || p->channels > 2) {
                return send_control_reply(ctrl_fd, vios::AudioStatus::VIRTIO_SND_S_BAD_MSG);
            }
            auto& sd = streams_[sid];
            sd.sample_rate = hz;
            sd.channels = p->channels;
            sd.format = p->format;
            sd.buffer_bytes = p->buffer_bytes;
            sd.period_bytes = p->period_bytes;
            stream_period_bytes_[sid].store(p->period_bytes, std::memory_order_release);
            const bool ok = backend_->configure_stream(sd);
            return send_control_reply(ctrl_fd, ok ? vios::AudioStatus::VIRTIO_SND_S_OK
                                                  : vios::AudioStatus::VIRTIO_SND_S_IO_ERR);
        }
        case vios::AudioCommandType::VIRTIO_SND_R_PCM_PREPARE: {
            if (n < static_cast<ssize_t>(sizeof(vios::virtio_snd_pcm_hdr))) return false;
            const uint32_t sid = reinterpret_cast<const vios::virtio_snd_pcm_hdr*>(buf)->stream_id;
            const bool ok = (sid < streams_.size()) && backend_->prepare_stream(sid);
            return send_control_reply(ctrl_fd, ok ? vios::AudioStatus::VIRTIO_SND_S_OK
                                                  : vios::AudioStatus::VIRTIO_SND_S_BAD_MSG);
        }
        case vios::AudioCommandType::VIRTIO_SND_R_PCM_START: {
            if (n < static_cast<ssize_t>(sizeof(vios::virtio_snd_pcm_hdr))) return false;
            const uint32_t sid = reinterpret_cast<const vios::virtio_snd_pcm_hdr*>(buf)->stream_id;
            const bool ok = (sid < streams_.size()) && backend_->start_stream(sid);
            return send_control_reply(ctrl_fd, ok ? vios::AudioStatus::VIRTIO_SND_S_OK
                                                  : vios::AudioStatus::VIRTIO_SND_S_BAD_MSG);
        }
        case vios::AudioCommandType::VIRTIO_SND_R_PCM_STOP: {
            if (n < static_cast<ssize_t>(sizeof(vios::virtio_snd_pcm_hdr))) return false;
            const uint32_t sid = reinterpret_cast<const vios::virtio_snd_pcm_hdr*>(buf)->stream_id;
            const bool ok = (sid < streams_.size()) && backend_->stop_stream(sid);
            return send_control_reply(ctrl_fd, ok ? vios::AudioStatus::VIRTIO_SND_S_OK
                                                  : vios::AudioStatus::VIRTIO_SND_S_BAD_MSG);
        }
        case vios::AudioCommandType::VIRTIO_SND_R_PCM_RELEASE: {
            if (n < static_cast<ssize_t>(sizeof(vios::virtio_snd_pcm_hdr))) return false;
            const uint32_t sid = reinterpret_cast<const vios::virtio_snd_pcm_hdr*>(buf)->stream_id;
            const bool ok = (sid < streams_.size()) && backend_->release_stream(sid);
            return send_control_reply(ctrl_fd, ok ? vios::AudioStatus::VIRTIO_SND_S_OK
                                                  : vios::AudioStatus::VIRTIO_SND_S_BAD_MSG);
        }
        default:
            return send_control_reply(ctrl_fd, vios::AudioStatus::VIRTIO_SND_S_NOT_SUPP);
    }
}

bool ViosServer::send_control_reply(int ctrl_fd, vios::AudioStatus status, const void* payload, size_t len) {
    std::vector<uint8_t> reply(sizeof(vios::virtio_snd_hdr) + len, 0);
    vios::virtio_snd_hdr hdr{static_cast<uint32_t>(status)};
    std::memcpy(reply.data(), &hdr, sizeof(hdr));
    if (payload && len > 0) {
        std::memcpy(reply.data() + sizeof(hdr), payload, len);
    }
    const ssize_t sent = send(ctrl_fd, reply.data(), reply.size(), kSendFlags);
    return sent == static_cast<ssize_t>(reply.size());
}

}  // namespace neurawin
