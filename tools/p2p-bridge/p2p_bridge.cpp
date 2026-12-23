// p2p_bridge: prototype for room-code co-op. Carries TCP connections over WebRTC data channels,
// so a joiner's PSO reaches the host's server as if it were local.
//
//   p2p_bridge host <ROOM> [--target 127.0.0.1:9500]   host: forwards channels to its server
//   p2p_bridge join <ROOM> [--listen 127.0.0.1:9600]   joiner: point PSO_SERVER at --listen
//   common: [--tracker wss://...] [--stun stun:host:port] [--turn turn:user:pass@host:port]
//           [--relay-only] [--verbose]
//
// Signaling goes through a public WebTorrent tracker (the room code picks the swarm), STUN through
// Google's public server. One PeerConnection per joiner; each TCP connection the joiner's game opens
// becomes one data channel ("tcp"), and the host opens a matching TCP connection to its server.
// Prototype only: Windows-only sockets; the SDP goes to the tracker unencrypted, and the tracker's
// TLS certificate isn't verified (libdatachannel skips that on Windows).

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <rtc/rtc.hpp>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>

using json = nlohmann::json;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

// ── Options and logging ──────────────────────────────────────────────

struct Options {
    std::string mode, room;
    std::string tracker = "wss://tracker.webtorrent.dev";
    std::string stun = "stun:stun.l.google.com:19302";
    std::string turn;
    std::string target = "127.0.0.1:9500";
    std::string listen = "127.0.0.1:9600";
    bool relay_only = false;
    bool verbose = false;
};
static Options g_opt;

static std::mutex g_log_mutex;
static const Clock::time_point g_start = Clock::now();

static void logf(const char *fmt, ...) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    double t = std::chrono::duration<double>(Clock::now() - g_start).count();
    fprintf(stderr, "[%8.2f] ", t);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

// ── Helpers ──────────────────────────────────────────────────────────

static std::string random_id() {
    static const char alphabet[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    std::random_device rd;
    std::string s;
    for (int i = 0; i < 20; i++) s += alphabet[rd() % 36];
    return s;
}

// The tracker wants a 20-byte info_hash; 20 hex characters are 20 bytes.
static std::string room_hash(const std::string &room) {
    uint64_t h1 = 1469598103934665603ULL, h2 = 0x9E3779B97F4A7C15ULL;
    for (unsigned char c : "phorever-p2p/" + room) {
        h1 = (h1 ^ c) * 1099511628211ULL;
        h2 = ((h2 ^ c) * 0x100000001B3ULL) ^ (h2 >> 29);
    }
    char buf[33];
    snprintf(buf, sizeof buf, "%016llx%016llx", (unsigned long long)h1, (unsigned long long)h2);
    return std::string(buf, 20);
}

static bool parse_hostport(const std::string &s, sockaddr_in &out) {
    size_t colon = s.rfind(':');
    if (colon == std::string::npos) return false;
    memset(&out, 0, sizeof out);
    out.sin_family = AF_INET;
    out.sin_port = htons((u_short)atoi(s.c_str() + colon + 1));
    return inet_pton(AF_INET, s.substr(0, colon).c_str(), &out.sin_addr) == 1;
}

// "3 host, 1 srflx" from the a=candidate lines of an SDP.
static std::string candidate_summary(const std::string &sdp) {
    std::map<std::string, int> counts;
    size_t pos = 0;
    while ((pos = sdp.find(" typ ", pos)) != std::string::npos) {
        pos += 5;
        counts[sdp.substr(pos, sdp.find_first_of(" \r\n", pos) - pos)]++;
    }
    std::string out;
    for (auto &[type, n] : counts) out += (out.empty() ? "" : ", ") + std::to_string(n) + " " + type;
    return out.empty() ? "none" : out;
}

static std::shared_ptr<rtc::PeerConnection> make_peer_connection() {
    rtc::Configuration cfg;
    cfg.iceServers.emplace_back(g_opt.stun);
    if (!g_opt.turn.empty()) cfg.iceServers.emplace_back(g_opt.turn);
    if (g_opt.relay_only) cfg.iceTransportPolicy = rtc::TransportPolicy::Relay;
    return std::make_shared<rtc::PeerConnection>(cfg);
}

static void log_selected_pair(rtc::PeerConnection &pc, const char *who) {
    rtc::Candidate local, remote;
    if (pc.getSelectedCandidatePair(&local, &remote))
        logf("%s: route local %s <-> remote %s", who, std::string(local).c_str(),
             std::string(remote).c_str());
}

// ── Pipe: one TCP socket <-> one data channel ────────────────────────

class Pipe : public std::enable_shared_from_this<Pipe> {
public:
    Pipe(SOCKET s, std::shared_ptr<rtc::DataChannel> dc, std::string name)
        : sock_(s), dc_(std::move(dc)), name_(std::move(name)) {}

    void start() {
        auto self = shared_from_this();
        dc_->onMessage([self](rtc::binary b) { self->to_socket(b); }, [](rtc::string) {});
        dc_->onClosed([self] { self->close("channel closed"); });
        dc_->onError([self](std::string e) { self->close(("channel error: " + e).c_str()); });
        // This thread must be the last owner. The callbacks own the pipe and the pipe owns the
        // channel, so if the library dropped the last callback itself, destroying the pipe would
        // clear that same callback again while it is being freed (heap corruption).
        std::thread([self] {
            while (!self->dc_->isOpen() && !self->closed_) std::this_thread::sleep_for(5ms);
            if (!self->closed_) logf("%s: open", self->name_.c_str());
            self->read_loop();
            self->dc_->resetCallbacks();
        }).detach();
    }

private:
    void read_loop() {
        char buf[16384];
        while (!closed_) {
            int n = recv(sock_, buf, sizeof buf, 0);
            if (n <= 0) break;
            while (dc_->bufferedAmount() > (1u << 20) && !closed_) std::this_thread::sleep_for(5ms);
            try {
                dc_->send(reinterpret_cast<const std::byte *>(buf), (size_t)n);
            } catch (const std::exception &e) {
                close(e.what());
                return;
            }
            up_ += n;
        }
        close("socket closed");
    }

    void to_socket(const rtc::binary &b) {
        const char *p = reinterpret_cast<const char *>(b.data());
        size_t left = b.size();
        while (left > 0 && !closed_) {
            int n = send(sock_, p, (int)left, 0);
            if (n <= 0) {
                close("socket send failed");
                return;
            }
            p += n;
            left -= (size_t)n;
        }
        down_ += b.size();
    }

    void close(const char *why) {
        if (closed_.exchange(true)) return;
        logf("%s: closed (%s), %llu bytes from socket, %llu bytes to socket", name_.c_str(), why,
             (unsigned long long)up_, (unsigned long long)down_);
        shutdown(sock_, SD_BOTH);
        closesocket(sock_);
        try {
            dc_->close();
        } catch (...) {
        }
    }

    SOCKET sock_;
    std::shared_ptr<rtc::DataChannel> dc_;
    std::string name_;
    std::atomic<bool> closed_{false};
    std::atomic<uint64_t> up_{0}, down_{0};
};

// ── Tracker (signaling) ──────────────────────────────────────────────

class Tracker {
public:
    std::function<void(const json &)> on_message;

    // Opens (or reopens) the WebSocket when it is closed. Call from the main loop.
    void maintain() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ws_ && !ws_->isClosed()) return;
        if (Clock::now() < next_attempt_) return;
        next_attempt_ = Clock::now() + 5s;
        // libdatachannel never verifies TLS certificates on Windows (it logs a warning and skips it).
        rtc::WebSocket::Configuration cfg;
        cfg.disableTlsVerification = true;
        ws_ = std::make_shared<rtc::WebSocket>(cfg);
        ws_->onOpen([] { logf("tracker: connected to %s", g_opt.tracker.c_str()); });
        ws_->onClosed([] { logf("tracker: disconnected"); });
        ws_->onError([](std::string e) { logf("tracker: error: %s", e.c_str()); });
        ws_->onMessage([this](rtc::message_variant m) {
            if (!std::holds_alternative<rtc::string>(m)) return;
            json j = json::parse(std::get<rtc::string>(m), nullptr, false);
            if (j.is_discarded()) return;
            if (j.contains("failure reason"))
                logf("tracker: failure: %s", j["failure reason"].dump().c_str());
            if (g_opt.verbose) logf("tracker <- %.300s", j.dump().c_str());
            if (on_message) on_message(j);
        });
        ws_->open(g_opt.tracker);
    }

    bool is_open() {
        std::lock_guard<std::mutex> lock(mutex_);
        return ws_ && ws_->isOpen();
    }

    bool send(const json &j) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ws_ || !ws_->isOpen()) return false;
        if (g_opt.verbose) logf("tracker -> %.300s", j.dump().c_str());
        return ws_->send(j.dump()), true;
    }

    void close() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ws_) ws_->close();
        ws_.reset();
    }

private:
    std::mutex mutex_;
    std::shared_ptr<rtc::WebSocket> ws_;
    Clock::time_point next_attempt_{};
};

static json base_announce(const std::string &info_hash, const std::string &peer_id) {
    return json{{"action", "announce"}, {"info_hash", info_hash}, {"peer_id", peer_id},
                {"uploaded", 0},        {"downloaded", 0},        {"left", 0}};
}

// ── Host ─────────────────────────────────────────────────────────────

static int run_host() {
    sockaddr_in target{};
    if (!parse_hostport(g_opt.target, target)) {
        logf("bad --target %s", g_opt.target.c_str());
        return 2;
    }
    const std::string info_hash = room_hash(g_opt.room), me = random_id();
    Tracker tracker;
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<rtc::PeerConnection>> peers;  // by joiner peer_id
    std::atomic<int> channel_seq{0};

    tracker.on_message = [&](const json &j) {
        if (!j.contains("offer") || !j.contains("peer_id") || !j.contains("offer_id")) return;
        std::string from = j["peer_id"], offer_id = j["offer_id"], sdp = j["offer"].value("sdp", "");
        std::string tag = "joiner " + from.substr(0, 6);
        logf("%s: offer received (candidates: %s)", tag.c_str(), candidate_summary(sdp).c_str());

        auto pc = make_peer_connection();
        std::weak_ptr<rtc::PeerConnection> weak = pc;
        pc->onStateChange([tag, weak](rtc::PeerConnection::State s) {
            std::ostringstream os;
            os << s;
            logf("%s: %s", tag.c_str(), os.str().c_str());
            if (auto p = weak.lock(); p && s == rtc::PeerConnection::State::Connected)
                log_selected_pair(*p, tag.c_str());
        });
        pc->onGatheringStateChange([&, tag, weak, from, offer_id](rtc::PeerConnection::GatheringState s) {
            auto p = weak.lock();
            if (!p || s != rtc::PeerConnection::GatheringState::Complete) return;
            std::string answer = std::string(*p->localDescription());
            logf("%s: sending answer (candidates: %s)", tag.c_str(), candidate_summary(answer).c_str());
            json a = base_announce(info_hash, me);
            a["to_peer_id"] = from;
            a["offer_id"] = offer_id;
            a["answer"] = {{"type", "answer"}, {"sdp", answer}};
            tracker.send(a);
        });
        pc->onDataChannel([&, tag](std::shared_ptr<rtc::DataChannel> dc) {
            if (dc->label() != "tcp") return;  // the joiner's "ctl" channel only keeps the link up
            std::string name = tag + " tcp#" + std::to_string(++channel_seq);
            SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s == INVALID_SOCKET || connect(s, (sockaddr *)&target, sizeof target) != 0) {
                logf("%s: connect to %s failed (%d)", name.c_str(), g_opt.target.c_str(), WSAGetLastError());
                if (s != INVALID_SOCKET) closesocket(s);
                dc->close();
                return;
            }
            std::make_shared<Pipe>(s, dc, name)->start();
        });
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (auto old = peers[from]) old->close();
            peers[from] = pc;
        }
        pc->setRemoteDescription(rtc::Description(sdp, "offer"));
    };

    logf("host: room %s, forwarding to %s", g_opt.room.c_str(), g_opt.target.c_str());
    Clock::time_point last_announce{};
    bool was_open = false;
    for (;;) {
        tracker.maintain();
        bool open = tracker.is_open();
        if (open && (!was_open || Clock::now() - last_announce > 60s)) {
            json a = base_announce(info_hash, me);
            a["numwant"] = 0;
            if (!was_open) a["event"] = "started";
            tracker.send(a);
            last_announce = Clock::now();
        }
        was_open = open;
        std::this_thread::sleep_for(500ms);
    }
}

// ── Joiner ───────────────────────────────────────────────────────────

static int run_join() {
    sockaddr_in listen_addr{};
    if (!parse_hostport(g_opt.listen, listen_addr)) {
        logf("bad --listen %s", g_opt.listen.c_str());
        return 2;
    }
    const std::string info_hash = room_hash(g_opt.room), me = random_id(), offer_id = random_id();
    Tracker tracker;
    std::mutex mutex;
    std::string offer_sdp;
    std::atomic<bool> answered{false}, connected{false}, failed{false};

    auto pc = make_peer_connection();
    pc->onStateChange([&](rtc::PeerConnection::State s) {
        std::ostringstream os;
        os << s;
        logf("host link: %s", os.str().c_str());
        if (s == rtc::PeerConnection::State::Connected) log_selected_pair(*pc, "host link");
        if (s == rtc::PeerConnection::State::Failed || s == rtc::PeerConnection::State::Disconnected ||
            s == rtc::PeerConnection::State::Closed)
            failed = true;
    });
    pc->onGatheringStateChange([&](rtc::PeerConnection::GatheringState s) {
        if (s != rtc::PeerConnection::GatheringState::Complete) return;
        std::lock_guard<std::mutex> lock(mutex);
        offer_sdp = std::string(*pc->localDescription());
        logf("join: offer ready (candidates: %s)", candidate_summary(offer_sdp).c_str());
    });
    auto ctl = pc->createDataChannel("ctl");
    ctl->onOpen([&] {
        logf("join: connected to host");
        connected = true;
    });

    tracker.on_message = [&](const json &j) {
        if (!j.contains("answer") || j.value("offer_id", "") != offer_id || answered.exchange(true)) return;
        std::string sdp = j["answer"].value("sdp", "");
        logf("join: answer received (candidates: %s)", candidate_summary(sdp).c_str());
        pc->setRemoteDescription(rtc::Description(sdp, "answer"));
    };

    logf("join: room %s", g_opt.room.c_str());
    Clock::time_point last_announce{};
    while (!connected) {
        if (failed) {
            logf("join: connection to host failed");
            return 1;
        }
        tracker.maintain();
        std::string offer;
        {
            std::lock_guard<std::mutex> lock(mutex);
            offer = offer_sdp;
        }
        if (!answered && !offer.empty() && tracker.is_open() && Clock::now() - last_announce > 10s) {
            json a = base_announce(info_hash, me);
            a["numwant"] = 1;
            a["event"] = "started";
            a["offers"] = json::array({{{"offer_id", offer_id}, {"offer", {{"type", "offer"}, {"sdp", offer}}}}});
            if (tracker.send(a)) logf("join: offer sent, waiting for the host");
            last_announce = Clock::now();
        }
        std::this_thread::sleep_for(200ms);
    }
    tracker.close();  // leave the swarm; the tracker isn't needed once connected

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    BOOL yes = TRUE;
    setsockopt(ls, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&yes, sizeof yes);
    if (bind(ls, (sockaddr *)&listen_addr, sizeof listen_addr) != 0 || listen(ls, 8) != 0) {
        logf("join: cannot listen on %s (%d)", g_opt.listen.c_str(), WSAGetLastError());
        return 1;
    }
    logf("join: listening on %s; start PSO with PSO_SERVER=%s", g_opt.listen.c_str(), g_opt.listen.c_str());

    std::thread stats([&] {
        while (!failed) {
            std::this_thread::sleep_for(10s);
            auto rtt = pc->rtt();
            logf("host link: rtt %s, %zu bytes sent, %zu received",
                 rtt ? (std::to_string(rtt->count()) + " ms").c_str() : "?", pc->bytesSent(),
                 pc->bytesReceived());
        }
        logf("join: lost the host");    // exit at once, so that join.bat links again before PSO retries
        _exit(1);
    });
    stats.detach();

    int seq = 0;
    for (;;) {
        SOCKET s = accept(ls, nullptr, nullptr);
        if (s == INVALID_SOCKET) continue;
        if (failed) {
            closesocket(s);
            logf("join: lost the host");
            return 1;
        }
        BOOL nodelay = TRUE;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, sizeof nodelay);
        std::string name = "tcp#" + std::to_string(++seq);
        std::make_shared<Pipe>(s, pc->createDataChannel("tcp"), name)->start();
    }
}

// ── main ─────────────────────────────────────────────────────────────

static void usage() {
    fprintf(stderr,
            "usage: p2p_bridge host <ROOM> [--target ip:port]\n"
            "       p2p_bridge join <ROOM> [--listen ip:port]\n"
            "  common: [--tracker wss://...] [--stun stun:host:port] [--turn turn:user:pass@host:port]\n"
            "          [--relay-only] [--verbose]\n");
}

int main(int argc, char **argv) {
    if (argc < 3) return usage(), 2;
    g_opt.mode = argv[1];
    g_opt.room = argv[2];
    for (auto &c : g_opt.room) c = (char)toupper((unsigned char)c);
    for (int i = 3; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--target") g_opt.target = next();
        else if (a == "--listen") g_opt.listen = next();
        else if (a == "--tracker") g_opt.tracker = next();
        else if (a == "--stun") g_opt.stun = next();
        else if (a == "--turn") g_opt.turn = next();
        else if (a == "--relay-only") g_opt.relay_only = true;
        else if (a == "--verbose") g_opt.verbose = true;
        else return usage(), 2;
    }
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    rtc::InitLogger(g_opt.verbose ? rtc::LogLevel::Info : rtc::LogLevel::Warning);
    if (g_opt.mode == "host") return run_host();
    if (g_opt.mode == "join") return run_join();
    return usage(), 2;
}
