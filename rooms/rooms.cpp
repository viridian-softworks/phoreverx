/* One worker thread runs a room. libdatachannel's callbacks come on its own
 * threads and only post work to it, so nothing here is reached by two threads
 * but the status, the inbox and the pipes. */
#include "net.h"
#include "rooms.h"
#include "server.h"

#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>
#include <vector>

#include <mbedtls/base64.h>
#include <mbedtls/gcm.h>
#include <mbedtls/pkcs5.h>
#include <nlohmann/json.hpp>
#include <rtc/rtc.hpp>

using json = nlohmann::json;
using std::string;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using State = rtc::PeerConnection::State;

/* Both sides try all of them; one in common is enough. [Online] Trackers in pso.ini
 * (PSO_ROOM_TRACKERS) replaces this list. */
static const char *const s_trackers[] = { "wss://tracker.webtorrent.dev", "wss://tracker.openwebtorrent.com",
                                          "wss://webtorrent.opentrackr.com/announce", "wss://open.ftorrent.com" };
static const char *const s_stun[] = { "stun:stun.l.google.com:19302", "stun:stun.cloudflare.com:3478" };

#define LINK_TIME    30s        /* from the answer to a link, or it won't come */
#define OFFER_LIFE   120s       /* then a new one: routers forget the old one's ports */
#define OFFER_COPIES 4          /* a tracker hands each to a random peer in the room, maybe another friend */
#define LINK_TRIES   2

/* ── Status, and which worker may write it ─────────────────── */

struct Run {
    std::atomic<bool> stop{ false };
    std::thread before;         /* the last room's worker, which must end first */
};
static std::mutex s_mutex;
static RoomStatus s_status;
static std::shared_ptr<Run> s_run;
static std::thread s_thread;
static std::atomic<unsigned short> s_port{ 0 };

static void logf(const char *fmt, ...)
{
    char line[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[ROOM] %s\n", line);
    fflush(stderr);
}

/* change(s_status), unless the room has been left. */
template <class F> static void update(const Run &run, F change)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_run.get() == &run && !run.stop)
        change(s_status);
}

static void say(const Run &run, int state, const string &text, int percent = -1)
{
    if (state == ROOM_FAILED)
        logf("failed: %s", text.c_str());
    update(run, [&](RoomStatus &s) {
        s.state = state;
        s.percent = percent;
        snprintf(s.text, sizeof s.text, "%s", text.c_str());
    });
}

/* ── Codes and keys ────────────────────────────────────────── */

/* 32 letters and digits, without those that look alike: I and 1, O and 0. */
static const char s_letters[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";

static string random_text(int n, const char *from, unsigned count)
{
    std::random_device rd;
    string s;
    while (n-- > 0)
        s += from[rd() % count];
    return s;
}

static string random_id() { return random_text(20, "abcdefghijklmnopqrstuvwxyz234567", 32); }

/* What the code gives: the name the trackers know the room by, and the key to
 * what is sent through them. Slow on purpose, as a tracker could otherwise try
 * every code against the name. */
struct Keys {
    string room;
    unsigned char key[32];

    explicit Keys(const string &code)
    {
        static const char salt[] = "phorever room 1";       /* another text: rooms of another kind */
        unsigned char out[10 + sizeof key];
        char hex[21];
        mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, (const unsigned char *)code.data(), code.size(),
                                      (const unsigned char *)salt, sizeof salt - 1, 300000, sizeof out, out);
        for (int i = 0; i < 10; i++)
            snprintf(hex + i * 2, 3, "%02x", out[i]);
        room = hex;
        memcpy(key, out + 10, sizeof key);
    }

    /* AES-256-GCM: nonce, tag, text, in base64. about says what the text is and
     * whose, so that one can't be passed off as another. */
    string seal(const string &text, const string &about) const
    {
        std::vector<unsigned char> box(28 + text.size()), out(box.size() * 4 / 3 + 8);
        std::random_device rd;
        mbedtls_gcm_context gcm;
        size_t n = 0;
        for (int i = 0; i < 12; i++)
            box[i] = (unsigned char)rd();
        mbedtls_gcm_init(&gcm);
        const bool ok = !mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256)
            && !mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT, text.size(), &box[0], 12,
                                          (const unsigned char *)about.data(), about.size(),
                                          (const unsigned char *)text.data(), box.data() + 28, 16, &box[12]);
        mbedtls_gcm_free(&gcm);
        if (!ok || mbedtls_base64_encode(out.data(), out.size(), &n, box.data(), box.size()))
            return "";
        return string((char *)out.data(), n);
    }

    string open(const string &sealed, const string &about) const    /* empty: not ours */
    {
        std::vector<unsigned char> box(sealed.size() + 1);
        mbedtls_gcm_context gcm;
        size_t n = 0;
        if (mbedtls_base64_decode(box.data(), box.size(), &n, (const unsigned char *)sealed.data(), sealed.size())
            || n <= 28)
            return "";
        std::vector<unsigned char> text(n - 28);
        mbedtls_gcm_init(&gcm);
        const bool ok = !mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256)
            && !mbedtls_gcm_auth_decrypt(&gcm, text.size(), &box[0], 12, (const unsigned char *)about.data(),
                                         about.size(), &box[12], 16, &box[28], text.data());
        mbedtls_gcm_free(&gcm);
        return ok ? string((char *)text.data(), text.size()) : "";
    }
};

/* ── Inbox: the worker's work ──────────────────────────────── */

class Inbox {
public:
    void post(std::function<void()> f)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!closed_)
            work_.push_back(std::move(f));
        cv_.notify_one();
    }
    /* What there is, after waiting for some, for a while. */
    void run()
    {
        std::deque<std::function<void()>> work;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait_for(lock, 200ms, [&] { return !work_.empty(); });
            work.swap(work_);
        }
        for (auto &f : work)
            f();
    }
    void close()        /* the rest may name what is gone */
    {
        std::deque<std::function<void()>> work;
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
        work.swap(work_);
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> work_;
    bool closed_ = false;
};
typedef std::shared_ptr<Inbox> InboxPtr;

/* ── Pipe: one of PSO's connections, as a data channel ─────── */

class Pipe : public std::enable_shared_from_this<Pipe> {
public:
    Pipe(sock_t s, std::shared_ptr<rtc::DataChannel> dc) : sock_(s), dc_(std::move(dc)) {}

    void start()
    {
        auto self = shared_from_this();
        dc_->onMessage([self](rtc::binary b) { self->to_socket(b); }, [](rtc::string) {});
        dc_->onClosed([self] { self->close(); });
        dc_->onError([self](string) { self->close(); });
        /* This thread is the last owner: the callbacks own the pipe and the pipe
         * the channel, so were the library to drop the last callback itself, it
         * would be freed while being freed. */
        std::thread([self] {
            const auto since = Clock::now();
            while (!self->dc_->isOpen() && !self->dc_->isClosed() && !self->closed_ && Clock::now() - since < 20s)
                std::this_thread::sleep_for(2ms);
            if (self->dc_->isOpen())
                self->from_socket();
            self->close();
            self->dc_->resetCallbacks();        /* waits for one that is running */
            sock_close(self->sock_);
        }).detach();
    }

private:
    void from_socket()
    {
        char buf[16384];
        while (!closed_) {
            const int n = (int)recv(sock_, buf, sizeof buf, 0);
            if (n <= 0)
                return;
            while (dc_->bufferedAmount() > (1u << 20) && !closed_)
                std::this_thread::sleep_for(5ms);
            try {
                dc_->send((const std::byte *)buf, (size_t)n);
            } catch (const std::exception &) {
                return;
            }
        }
    }
    void to_socket(const rtc::binary &b)
    {
        for (size_t at = 0; at < b.size() && !closed_;) {
            const int n = (int)send(sock_, (const char *)b.data() + at, (int)(b.size() - at), MSG_NOSIGNAL);
            if (n <= 0)
                return close();
            at += (size_t)n;
        }
    }
    void close()
    {
        if (closed_.exchange(true))
            return;
        shutdown(sock_, SHUT_RDWR);             /* wakes recv and send */
        dc_->close();
    }

    const sock_t sock_;
    const std::shared_ptr<rtc::DataChannel> dc_;
    std::atomic<bool> closed_{ false };
};

/* ── Trackers ──────────────────────────────────────────────── */

class Trackers {
public:
    Trackers(InboxPtr in, std::function<void(const json &)> heard) : in_(std::move(in)), heard_(std::move(heard))
    {
        const char *own = getenv("PSO_ROOM_TRACKER");       /* for tests */
        const char *list = getenv("PSO_ROOM_TRACKERS");     /* pso.ini, [Online] Trackers */
        if (own && *own)
            all_.push_back({ own });
        else if (list && *list) {
            std::istringstream words(list);
            for (string url; words >> url;)
                all_.push_back({ url });
        }
        if (all_.empty())
            for (const char *url : s_trackers)
                all_.push_back({ url });
    }
    ~Trackers() { close(); }

    /* Connects what isn't. */
    void tick()
    {
        for (One &t : all_) {
            if (!t.ws ? false : !t.ws->isClosed())
                continue;
            t.greeted = false;
            if (Clock::now() < t.next)
                continue;
            t.next = Clock::now() + 5s;
            rtc::WebSocket::Configuration cfg;
            /* The library can't check certificates on Windows. What goes through
             * is sealed with the room's key, whoever is at the other end. */
            cfg.disableTlsVerification = true;
            cfg.connectionTimeout = 10s;
            t.ws = std::make_shared<rtc::WebSocket>(cfg);
            t.ws->onMessage([in = in_, heard = heard_](rtc::message_variant m) {
                if (!std::holds_alternative<rtc::string>(m))
                    return;
                json j = json::parse(std::get<rtc::string>(m), nullptr, false);
                if (j.is_object())
                    in->post([heard, j] { heard(j); });
            });
            try {
                t.ws->open(t.url);
            } catch (const std::exception &e) {
                logf("%s: %s", t.url.c_str(), e.what());
            }
        }
    }
    bool open() const
    {
        for (const One &t : all_)
            if (t.ws && t.ws->isOpen())
                return true;
        return false;
    }
    /* To all of them, or only those that have just connected. */
    void send(const json &j, bool only_new = false)
    {
        for (One &t : all_) {
            if (!t.ws || !t.ws->isOpen() || (only_new && t.greeted))
                continue;
            if (!t.greeted)
                logf("connected to %s", t.url.c_str());
            t.greeted = true;
            try {
                t.ws->send(j.dump());
            } catch (const std::exception &) {      /* closed meanwhile: tick() sees it */
            }
        }
    }
    void close()
    {
        for (One &t : all_) {
            if (t.ws) {
                t.ws->resetCallbacks();
                t.ws->close();
            }
            t.ws.reset();
            t.greeted = false;
            t.next = {};
        }
    }

private:
    struct One {
        string url;
        std::shared_ptr<rtc::WebSocket> ws;
        Clock::time_point next{};
        bool greeted = false;
    };
    InboxPtr in_;
    std::function<void(const json &)> heard_;
    std::vector<One> all_;
};

static json announce(const Keys &keys, const string &me)
{
    return json{ { "action", "announce" }, { "info_hash", keys.room }, { "peer_id", me },
                 { "uploaded", 0 }, { "downloaded", 0 }, { "left", 1 }, { "numwant", 0 } };
}

static string text_of(const json &j, const char *key)
{
    auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<string>() : "";
}

/* ── One peer connection ───────────────────────────────────── */

/* "3 host, 1 srflx": how the other side might be reached, without the addresses. */
static string routes(const string &sdp)
{
    std::map<string, int> n;
    string out;
    for (size_t p = 0; (p = sdp.find(" typ ", p)) != string::npos;) {
        p += 5;
        n[sdp.substr(p, sdp.find_first_of(" \r\n", p) - p)]++;
    }
    for (auto &[type, count] : n)
        out += (out.empty() ? "" : ", ") + std::to_string(count) + " " + type;
    return out.empty() ? "none" : out;
}

static std::shared_ptr<rtc::PeerConnection> make_connection()
{
    rtc::Configuration cfg;
    const char *relay = getenv("PSO_ROOM_RELAY");
    for (const char *url : s_stun)
        cfg.iceServers.emplace_back(url);
    if (relay && *relay)
        try {
            cfg.iceServers.emplace_back(relay);
        } catch (const std::exception &e) {
            logf("pso.ini, Relay: %s", e.what());
        }
    return std::make_shared<rtc::PeerConnection>(cfg);
}

static void drop(std::shared_ptr<rtc::PeerConnection> &pc)
{
    if (pc) {
        pc->resetCallbacks();
        pc->close();
    }
    pc.reset();
}

static bool over(State s) { return s == State::Disconnected || s == State::Failed || s == State::Closed; }

static void log_route(rtc::PeerConnection &pc)
{
    rtc::Candidate a, b;
    std::ostringstream type;
    if (pc.getSelectedCandidatePair(&a, &b)) {
        type << a.type() << " to " << b.type();
        logf("route: %s", type.str().c_str());
    }
}

/* A name from the other side: what a gamertag may have, and no more. */
static string clean_name(const string &s)
{
    string out;
    for (char c : s)
        if (out.size() < 15 && (isalnum((unsigned char)c) || c == ' '))
            out += c;
    return out.empty() ? "Friend" : out;
}

/* ── Host ──────────────────────────────────────────────────── */

class Host {
public:
    Host(Run &run, const string &code, const string &name)
        : run_(run), keys_(code), name_(name), in_(std::make_shared<Inbox>()),
          trackers_(in_, [this](const json &j) { heard(j); }) {}

    void run()
    {
        unsigned short port = 0;
        string wrong;

        if (server_have() == ROOM_SERVER_MISSING) {
            say(run_, ROOM_PREPARING, "Downloading newserv, the PSO server.", 0);
            wrong = server_download(run_.stop, [this](int percent) {
                say(run_, ROOM_PREPARING, percent < 100 ? "Downloading newserv, the PSO server." : "Unpacking newserv.",
                    percent);
            });
        }
        if (wrong.empty() && !run_.stop) {
            say(run_, ROOM_PREPARING, "Starting the server.");
            wrong = server_start(run_.stop, port);
        }
        if (wrong.empty() && !run_.stop) {
            s_port = port_ = port;
            serve();
        }
        s_port = 0;
        in_->close();
        for (auto &[id, f] : friends_)
            drop(f.pc);
        server_stop();
        if (!wrong.empty())
            say(run_, ROOM_FAILED, wrong);
    }

private:
    struct Friend {
        std::shared_ptr<rtc::PeerConnection> pc;
        std::shared_ptr<rtc::DataChannel> ctl;
        string answer, offer_id, name;      /* name: linked */
        Clock::time_point since = Clock::now(), answered{};
        bool lost = false;
    };

    void serve()
    {
        Clock::time_point greeted{};
        began_ = Clock::now();
        logf("open");
        while (!run_.stop) {
            in_->run();
            trackers_.tick();
            const bool again = Clock::now() - greeted > 60s;    /* or they forget us */
            trackers_.send(announce(keys_, me_), !again);
            if (again)
                greeted = Clock::now();
            for (auto i = friends_.begin(); i != friends_.end();) {
                Friend &f = i->second;
                if (f.lost || (f.name.empty() && Clock::now() - f.since > LINK_TIME + 15s)) {
                    logf("%s left", f.name.empty() ? "someone who never linked" : f.name.c_str());
                    drop(f.pc);
                    i = friends_.erase(i);
                } else {
                    ++i;
                }
            }
            if (!server_running()) {
                say(run_, ROOM_FAILED, "The server stopped. Its last words are in newserv/newserv.log.");
                return;
            }
            show();
        }
    }

    void show()
    {
        const bool open = trackers_.open();
        update(run_, [&](RoomStatus &s) {
            s.state = ROOM_WAITING;
            s.percent = -1;
            s.friends = 0;
            memset(s.names, 0, sizeof s.names);
            for (auto &[id, f] : friends_)
                if (!f.name.empty() && s.friends < ROOM_FRIENDS)
                    snprintf(s.names[s.friends++], sizeof s.names[0], "%s", f.name.c_str());
            snprintf(s.text, sizeof s.text, "%s", open ? "The room is open. Give your friends the code."
                     : Clock::now() - began_ < 15s ? "Opening the room."
                     : "Can't reach the service that brings friends together. Trying again.");
        });
    }

    int linked() const
    {
        int n = 0;
        for (auto &[id, f] : friends_)
            n += !f.name.empty();
        return n;
    }

    void answer(const string &from, Friend &f)
    {
        json a = announce(keys_, me_);
        a["to_peer_id"] = from;
        a["offer_id"] = f.offer_id;
        a["answer"] = { { "type", "answer" }, { "sdp", f.answer } };
        trackers_.send(a);
        f.answered = Clock::now();
    }

    void heard(const json &j)
    {
        const string from = text_of(j, "peer_id"), offer_id = text_of(j, "offer_id");
        auto offer = j.find("offer");
        if (offer == j.end() || !offer->is_object() || from.empty() || from == me_)
            return;
        auto known = friends_.find(from);
        if (known != friends_.end()) {      /* another copy; asked again, the answer was lost */
            Friend &f = known->second;
            if (!f.answer.empty() && f.name.empty() && Clock::now() - f.answered > 5s) {
                f.offer_id = offer_id;
                answer(from, f);
            }
            return;
        }
        const string sdp = keys_.open(text_of(*offer, "sdp"), "offer " + from);
        if (sdp.empty() || linked() >= ROOM_FRIENDS || friends_.size() >= 8)
            return;
        logf("a friend asks to join (routes: %s)", routes(sdp).c_str());

        Friend f;
        f.offer_id = offer_id;
        f.pc = make_connection();
        std::weak_ptr<rtc::PeerConnection> weak = f.pc;
        f.pc->onStateChange([this, in = in_, from, weak](State s) {
            in->post([this, from, weak, s] {
                auto i = friends_.find(from);
                if (i == friends_.end())
                    return;
                if (s == State::Connected)
                    if (auto pc = weak.lock())
                        log_route(*pc);
                if (over(s))
                    i->second.lost = true;
            });
        });
        f.pc->onGatheringStateChange([this, in = in_, from, weak](rtc::PeerConnection::GatheringState s) {
            if (s != rtc::PeerConnection::GatheringState::Complete)
                return;
            in->post([this, from, weak] {
                auto i = friends_.find(from);
                auto pc = weak.lock();
                if (i == friends_.end() || !pc || !pc->localDescription())
                    return;
                const string sdp = string(*pc->localDescription());
                logf("answering (routes: %s)", routes(sdp).c_str());
                i->second.answer = keys_.seal(sdp, "answer " + from);
                answer(from, i->second);
            });
        });
        f.pc->onDataChannel([this, in = in_, from](std::shared_ptr<rtc::DataChannel> dc) {
            in->post([this, from, dc] { channel(from, dc); });
        });
        auto pc = f.pc;
        friends_[from] = std::move(f);
        try {
            pc->setRemoteDescription(rtc::Description(sdp, "offer"));
        } catch (const std::exception &e) {
            logf("bad offer: %s", e.what());
            friends_[from].lost = true;
        }
    }

    void channel(const string &from, const std::shared_ptr<rtc::DataChannel> &dc)
    {
        auto i = friends_.find(from);
        if (i == friends_.end())
            return;
        if (dc->label() == "tcp") {
            const sock_t s = connect_local(port_);
            if (s == SOCK_NONE)
                dc->close();
            else
                std::make_shared<Pipe>(s, dc)->start();
        } else if (dc->label() == "ctl") {
            i->second.ctl = dc;
            dc->onMessage([](rtc::binary) {}, [this, in = in_, from](rtc::string name) {
                in->post([this, from, name] {
                    auto i = friends_.find(from);
                    if (i == friends_.end() || !i->second.name.empty())
                        return;
                    i->second.name = clean_name(name);
                    logf("%s joined", i->second.name.c_str());
                    try {
                        i->second.ctl->send(name_);
                    } catch (const std::exception &) {
                    }
                });
            });
        }
    }

    Run &run_;
    const Keys keys_;
    const string name_, me_ = random_id();
    InboxPtr in_;
    std::map<string, Friend> friends_;      /* by their peer_id */
    unsigned short port_ = 0;
    Clock::time_point began_{};
    Trackers trackers_;
};

/* ── Friend ────────────────────────────────────────────────── */

class Guest {
public:
    Guest(Run &run, const string &code, const string &name)
        : run_(run), keys_(code), name_(name), in_(std::make_shared<Inbox>()),
          trackers_(in_, [this](const json &j) { heard(j); }) {}

    void run()
    {
        unsigned short port = 0;
        const sock_t listener = listen_local(&port);
        if (listener == SOCK_NONE)
            return say(run_, ROOM_FAILED, "Windows gave the room no port to listen on.");
        /* PSO's connections. Without a link they end at once, and PSO says so. */
        std::thread taker([this, in = in_, listener] {
            for (;;) {
                const sock_t s = accept(listener, nullptr, nullptr);
                if (s == SOCK_NONE)
                    return;
                in->post([this, s] { taken(s); });
            }
        });
        s_port = port;
        say(run_, ROOM_WAITING, "Looking for the room.");
        ask();
        while (!run_.stop && !failed_) {
            in_->run();
            tick();
        }
        s_port = 0;
        shutdown(listener, SHUT_RDWR);
        sock_close(listener);
        taker.join();
        in_->close();
        drop(pc_);
        if (failed_)
            say(run_, ROOM_FAILED, "The room is there, but your network and the host's can't be joined directly. "
                                   "Another network on either side may work.");
    }

private:
    void ask()                  /* a new offer */
    {
        const int n = ++attempt_;
        drop(pc_);
        ctl_.reset();
        me_ = random_id();
        offer_.clear();
        answered_ = linked_ = lost_ = false;
        since_ = Clock::now();
        asked_ = {};
        pc_ = make_connection();
        std::weak_ptr<rtc::PeerConnection> weak = pc_;
        pc_->onStateChange([this, in = in_, n](State s) {
            if (over(s))
                in->post([this, n] { lost_ = lost_ || n == attempt_; });
        });
        pc_->onGatheringStateChange([this, in = in_, n, weak](rtc::PeerConnection::GatheringState s) {
            if (s != rtc::PeerConnection::GatheringState::Complete)
                return;
            in->post([this, n, weak] {
                auto pc = weak.lock();
                if (n != attempt_ || !pc || !pc->localDescription())
                    return;
                const string sdp = string(*pc->localDescription());
                logf("asking to join (routes: %s)", routes(sdp).c_str());
                offer_ = keys_.seal(sdp, "offer " + me_);
            });
        });
        ctl_ = pc_->createDataChannel("ctl");
        std::weak_ptr<rtc::DataChannel> ctl = ctl_;
        ctl_->onOpen([ctl, name = name_] {
            if (auto dc = ctl.lock())
                dc->send(name);
        });
        ctl_->onMessage([](rtc::binary) {}, [this, in = in_, n](rtc::string host) {
            in->post([this, n, host] { link(n, clean_name(host)); });
        });
    }

    void link(int n, const string &host)
    {
        if (n != attempt_ || linked_)
            return;
        linked_ = true;
        tries_ = 0;
        trackers_.close();
        logf("linked with %s", host.c_str());
        log_route(*pc_);
        update(run_, [&](RoomStatus &s) {
            s.state = ROOM_LINKED;
            snprintf(s.names[0], sizeof s.names[0], "%s", host.c_str());
            snprintf(s.text, sizeof s.text, "You're in %s's room. In the game, choose ONLINE GAME.", host.c_str());
        });
    }

    void tick()
    {
        const auto now = Clock::now();
        if (linked_) {
            if (lost_) {
                logf("lost the host");
                say(run_, ROOM_WAITING, "The link to the host was lost. Looking for the room again.");
                looking_ = Clock::now();
                ask();
            }
            return;
        }
        trackers_.tick();
        if (!answered_ && now - looking_ > 25s) {
            looking_ = now;
            say(run_, ROOM_WAITING, trackers_.open()
                ? "No such room yet. Check the code, and that your friend's room is open. Still looking."
                : "Can't reach the service that brings friends together. Trying again.");
        }
        if (answered_ ? lost_ || now - since_ > LINK_TIME : lost_ || now - since_ > OFFER_LIFE) {
            if (answered_) {
                logf("no link (try %d)", tries_ + 1);
                failed_ = ++tries_ >= LINK_TRIES;
            }
            if (!failed_)
                ask();
            return;
        }
        if (!answered_ && !offer_.empty()) {
            const bool again = now - asked_ > 10s;
            json a = announce(keys_, me_), offers = json::array();
            for (int i = 0; i < OFFER_COPIES; i++)
                offers.push_back({ { "offer_id", random_id() }, { "offer", { { "type", "offer" }, { "sdp", offer_ } } } });
            a["numwant"] = OFFER_COPIES;
            a["offers"] = offers;
            trackers_.send(a, !again);
            if (again && trackers_.open())
                asked_ = now;
        }
    }

    void heard(const json &j)
    {
        auto answer = j.find("answer");
        if (answered_ || linked_ || answer == j.end() || !answer->is_object())
            return;
        const string sdp = keys_.open(text_of(*answer, "sdp"), "answer " + me_);
        if (sdp.empty())
            return;
        logf("the host answered (routes: %s)", routes(sdp).c_str());
        answered_ = true;
        since_ = Clock::now();
        say(run_, ROOM_WAITING, "Found the room. Joining.");
        try {
            pc_->setRemoteDescription(rtc::Description(sdp, "answer"));
        } catch (const std::exception &e) {
            logf("bad answer: %s", e.what());
            lost_ = true;
        }
    }

    void taken(sock_t s)
    {
        const int yes = 1;
        if (!linked_ || lost_) {
            sock_close(s);
            return;
        }
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&yes, sizeof yes);
        try {
            std::make_shared<Pipe>(s, pc_->createDataChannel("tcp"))->start();
        } catch (const std::exception &) {
            sock_close(s);
        }
    }

    Run &run_;
    const Keys keys_;
    const string name_;
    string me_;                 /* new with each attempt */
    InboxPtr in_;
    std::shared_ptr<rtc::PeerConnection> pc_;
    std::shared_ptr<rtc::DataChannel> ctl_;
    string offer_;              /* sealed, once the routes are known */
    int attempt_ = 0, tries_ = 0;
    bool answered_ = false, linked_ = false, lost_ = false, failed_ = false;
    Clock::time_point since_{}, asked_{}, looking_ = Clock::now();
    Trackers trackers_;
};

/* ── The interface ─────────────────────────────────────────── */

/* Under s_mutex. The worker ends by itself; the next one waits for it. */
static void stop_locked()
{
    if (s_run)
        s_run->stop = true;
    s_run.reset();
    s_status = RoomStatus();
    s_status.percent = -1;
    s_port = 0;
}

template <class Room> static void begin(const string &code, const string &name, bool hosting)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    stop_locked();
    auto run = std::make_shared<Run>();
    run->before = std::move(s_thread);
    s_run = run;
    s_status.state = hosting ? ROOM_PREPARING : ROOM_WAITING;
    s_status.hosting = hosting;
    snprintf(s_status.code, sizeof s_status.code, "%s", code.c_str());
    s_thread = std::thread([run, code, name] {
        if (run->before.joinable())
            run->before.join();
#if defined(_WIN32)
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
        rtc::InitLogger(getenv("PSO_ROOM_LOG") ? rtc::LogLevel::Info : rtc::LogLevel::None);
        try {
            if (!run->stop)
                Room(*run, code, name).run();
        } catch (const std::exception &e) {
            logf("%s", e.what());
            say(*run, ROOM_FAILED, "The room stopped working. Try again.");
        }
    });
}

static void host(const char *name)
{
    begin<Host>(random_text(ROOM_CODE_LEN, s_letters, 32), clean_name(name), true);
}

static int read_code(const char *typed, char out[ROOM_CODE_LEN + 1])
{
    int n = 0;
    for (; *typed; typed++) {
        const char c = (char)toupper((unsigned char)*typed);
        if (c == ' ' || c == '-')
            continue;
        if (n == ROOM_CODE_LEN || !strchr(s_letters, c))
            return 0;
        out[n++] = c;
    }
    out[n] = 0;
    return n == ROOM_CODE_LEN;
}

static void join(const char *code, const char *name)
{
    char clean[ROOM_CODE_LEN + 1];
    if (read_code(code, clean))
        begin<Guest>(clean, clean_name(name), false);
}

static void leave()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    stop_locked();
}

static void status(RoomStatus *out)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    *out = s_status;
}

const RoomsApi g_rooms = { server_have, host, join, leave, status, read_code };

unsigned short rooms_port(void) { return s_port; }

void rooms_from_env(void)
{
    const char *room = getenv("PSO_ROOM");
    if (!room || !*room)
        return;
    if (strcmp(room, "host")) {
        join(room, "Friend");
    } else {
        host("Host");
        logf("code %s", s_status.code);
    }
}

void rooms_end(void)
{
    leave();
    if (s_thread.joinable())
        s_thread.join();
}
