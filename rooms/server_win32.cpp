#include "server.h"
#include "net.h"
#include "rooms.h"

#include <windows.h>
#include <winhttp.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>

#include <mbedtls/sha256.h>

namespace fs = std::filesystem;
using std::string;

/* One fixed release, checked against its checksum: https://github.com/fuzziqersoftware/newserv/releases */
#define RELEASE_HOST L"github.com"
#define RELEASE_PATH L"/fuzziqersoftware/newserv/releases/download/v2026-12-10/release.zip"
#define RELEASE_SIZE 46607983
static const unsigned char s_release_sha[32] = {
    0x62, 0x12, 0x07, 0xba, 0x14, 0x60, 0xc5, 0x2e, 0x0a, 0x8f, 0x5b, 0x20, 0xfc, 0xe2, 0x52, 0x05,
    0x27, 0x3c, 0x3f, 0x16, 0x65, 0x78, 0x03, 0xca, 0xbe, 0xaf, 0xc2, 0x5f, 0xb9, 0x08, 0xbe, 0xef };

static HANDLE s_job, s_process, s_stdin;

static fs::path home() { return fs::absolute("newserv"); }
static fs::path program() { return home() / "newserv-windows.exe"; }
static fs::path config() { return home() / "system" / "config.json"; }

int server_have()
{
    std::error_code ec;
    return fs::exists(program(), ec) && fs::exists(config(), ec) ? ROOM_SERVER_READY : ROOM_SERVER_MISSING;
}

/* ── Programs: newserv, and Windows' own tar to unpack it ──── */

/* In the job, hidden, with out as its output and in as its input, and no other
 * handle of ours. */
static HANDLE run(const fs::path &exe, const std::wstring &args, const fs::path &dir, HANDLE job, HANDLE in, HANDLE out)
{
    STARTUPINFOEXW si = {};
    PROCESS_INFORMATION pi = {};
    HANDLE handles[] = { in, out };
    std::wstring command = L"\"" + exe.wstring() + L"\" " + args;
    SIZE_T size = 0;

    InitializeProcThreadAttributeList(nullptr, 2, 0, &size);
    string list(size, '\0');
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in;
    si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = out;
    si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)&list[0];
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 2, 0, &size))
        return nullptr;
    const bool ok = UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof job,
                                              nullptr, nullptr)
        && UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof handles,
                                     nullptr, nullptr)
        && CreateProcessW(exe.c_str(), &command[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                          nullptr, dir.c_str(), &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(si.lpAttributeList);
    if (!ok)
        return nullptr;
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

/* Ends what is in it when it is closed, or when this program ends, however that is. */
static HANDLE make_job()
{
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits);
    return job;
}

static HANDLE open_log(const fs::path &path)
{
    SECURITY_ATTRIBUTES inherit = { sizeof inherit, nullptr, TRUE };
    return CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

/* ── Download ──────────────────────────────────────────────── */

struct CloseInternet {
    void operator()(void *h) const { WinHttpCloseHandle(h); }
};
typedef std::unique_ptr<void, CloseInternet> Internet;

static const char s_no_download[] = "newserv could not be downloaded. Check the internet connection and try again.";

static string fetch(const fs::path &to, const std::atomic<bool> &stop, const std::function<void(int)> &progress)
{
    Internet session(WinHttpOpen(L"PhoreverX", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0));
    if (!session)
        return s_no_download;
    WinHttpSetTimeouts(session.get(), 8000, 8000, 8000, 8000);
    Internet server(WinHttpConnect(session.get(), RELEASE_HOST, INTERNET_DEFAULT_HTTPS_PORT, 0));
    Internet request(server ? WinHttpOpenRequest(server.get(), L"GET", RELEASE_PATH, nullptr, nullptr, nullptr,
                                                 WINHTTP_FLAG_SECURE) : nullptr);
    DWORD code = 0, size = sizeof code, n = 0;
    if (!request || !WinHttpSendRequest(request.get(), nullptr, 0, nullptr, 0, 0, 0)
        || !WinHttpReceiveResponse(request.get(), nullptr)
        || !WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &code,
                                &size, nullptr)
        || code != 200)
        return s_no_download;

    std::ofstream file(to, std::ios::binary);
    std::string block(1 << 16, '\0');
    unsigned char sha[32];
    long long got = 0;
    int shown = -1;
    mbedtls_sha256_context hash;
    mbedtls_sha256_init(&hash);
    mbedtls_sha256_starts(&hash, 0);
    bool ok = true;
    while (!stop && (ok = WinHttpReadData(request.get(), &block[0], (DWORD)block.size(), &n) != 0) && n) {
        mbedtls_sha256_update(&hash, (const unsigned char *)block.data(), n);
        file.write(block.data(), n);
        got += n;
        const int percent = (int)(got * 99 / RELEASE_SIZE);
        if (percent != shown && percent < 100)
            progress(shown = percent);
        if (got > RELEASE_SIZE)
            break;
    }
    mbedtls_sha256_finish(&hash, sha);
    mbedtls_sha256_free(&hash);
    file.close();
    if (stop)
        return "Stopped.";
    if (!ok)
        return s_no_download;
    if (!file)
        return "newserv could not be saved. It needs about 100 MB of free space in PhoreverX's folder.";
    if (memcmp(sha, s_release_sha, sizeof sha))
        return "The newserv that was downloaded isn't the one expected, so it wasn't used. Try again later.";
    return "";
}

string server_download(const std::atomic<bool> &stop, const std::function<void(int percent)> &progress)
{
    const fs::path part = fs::absolute("newserv.part"), zip = part / "release.zip";
    std::error_code ec;
    wchar_t system[MAX_PATH] = {};

    fs::remove_all(part, ec);
    if (!fs::create_directories(part, ec))
        return "PhoreverX can't write to its own folder, so newserv has no place to go.";
    string wrong = fetch(zip, stop, progress);
    if (wrong.empty()) {
        progress(100);
        GetSystemDirectoryW(system, MAX_PATH);
        HANDLE job = make_job(), log = open_log(part / "unpack.log");
        SECURITY_ATTRIBUTES inherit = { sizeof inherit, nullptr, TRUE };
        HANDLE nothing = CreateFileW(L"NUL", GENERIC_READ, 0, &inherit, OPEN_EXISTING, 0, nullptr);
        HANDLE tar = run(fs::path(system) / "tar.exe",
                         L"-xf release.zip release/newserv-windows.exe release/README.md release/system", part, job,
                         nothing, log);
        DWORD code = 1;
        if (tar) {
            while (WaitForSingleObject(tar, 100) == WAIT_TIMEOUT && !stop)
                ;
            GetExitCodeProcess(tar, &code);
            CloseHandle(tar);
        }
        CloseHandle(job);
        CloseHandle(log);
        CloseHandle(nothing);
        if (stop)
            wrong = "Stopped.";
        else if (code)
            wrong = "newserv could not be unpacked. It needs about 100 MB of free space in PhoreverX's folder.";
        else
            fs::rename(part / "release", home(), ec);
        if (ec)
            wrong = "newserv could not be put in place. If there is a folder named newserv beside the game, move it away.";
    }
    fs::remove_all(part, ec);
    return wrong;
}

/* ── Settings: the release's own, with ours in place of a few ── */

/* The end of the JSON value at i: the comma or bracket after it. newserv's file
 * also has // comments. */
static size_t value_end(const string &s, size_t i)
{
    int depth = 0;
    for (; i < s.size(); i++) {
        if (s[i] == '"') {
            for (i++; i < s.size() && s[i] != '"'; i++)
                i += s[i] == '\\';
        } else if (s[i] == '/' && i + 1 < s.size() && s[i + 1] == '/') {
            i = s.find('\n', i);
            if (i == string::npos)
                break;
        } else if (s[i] == '[' || s[i] == '{') {
            depth++;
        } else if (s[i] == ']' || s[i] == '}') {
            if (!depth--)
                return i;
        } else if (s[i] == ',' && !depth) {
            return i;
        }
    }
    return string::npos;
}

static bool set_key(string &s, const char *key, const string &value, const char *indent = "\n  ")
{
    const string name = string(indent) + '"' + key + "\":";     /* the outer object's, by its indent */
    const size_t at = s.find(name);
    const size_t end = at == string::npos ? at : value_end(s, at + name.size());
    if (end == string::npos)
        return false;
    s.replace(at + name.size(), end - at - name.size(), " " + value);
    return true;
}

static bool write_config(unsigned short port)
{
    std::ifstream in(config(), std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    in.close();
    string s = text.str();
    /* Only this PC can reach it: friends come through the room. */
    const string local = "\"127.0.0.1\"";
    if (!set_key(s, "ServerName", "\"PhoreverX\"") || !set_key(s, "LocalAddress", local)
        || !set_key(s, "ExternalAddress", local) || !set_key(s, "DNSServerPort", "0")
        || !set_key(s, "PortConfiguration",
                    "{ \"xb\": [[\"127.0.0.1\", " + std::to_string(port) + "], \"xb\", \"game_server\"] }")
        || !set_key(s, "IPStackListen", "[]") || !set_key(s, "PPPStackListen", "[]")
        || !set_key(s, "PPPRawListen", "[]") || !set_key(s, "HTTPListen", "[]")
        /* Everything PSO sends, what players say to each other included. */
        || !set_key(s, "CommandData", "\"WARNING\"", "\n    "))
        return false;
    std::ofstream out(config(), std::ios::binary);
    out << s;
    out.close();
    return !!out;
}

/* ── Running it ────────────────────────────────────────────── */

string server_start(const std::atomic<bool> &stop, unsigned short &port)
{
    SECURITY_ATTRIBUTES inherit = { sizeof inherit, nullptr, TRUE };
    HANDLE in = nullptr;

    server_stop();
    port = 0;
    const sock_t probe = listen_local(&port);       /* a free port */
    if (probe == SOCK_NONE)
        return "Windows gave the server no port to listen on.";
    sock_close(probe);
    if (!write_config(port))
        return "newserv's settings could not be written. Delete the newserv folder beside the game to get it anew.";

    /* A pipe for its input, which stays open and silent: with any other it takes
     * itself to be at a terminal, or ends. */
    HANDLE log = open_log(home() / "newserv.log");
    s_job = make_job();
    if (CreatePipe(&in, &s_stdin, &inherit, 0)) {
        SetHandleInformation(s_stdin, HANDLE_FLAG_INHERIT, 0);
        s_process = run(program(), L"", home(), s_job, in, log);
        CloseHandle(in);
    }
    CloseHandle(log);
    if (!s_process) {
        server_stop();
        return "newserv could not be started. A virus scanner may have blocked it.";
    }
    for (int i = 0; i < 600 && !stop && server_running(); i++) {
        const sock_t s = connect_local(port);
        if (s != SOCK_NONE) {
            sock_close(s);
            return "";
        }
        Sleep(100);
    }
    server_stop();
    return stop ? "Stopped." : "newserv did not start. Its last words are in newserv/newserv.log.";
}

bool server_running() { return s_process && WaitForSingleObject(s_process, 0) == WAIT_TIMEOUT; }

void server_stop()
{
    if (s_job)
        TerminateJobObject(s_job, 0);
    if (s_process)
        WaitForSingleObject(s_process, 5000);
    for (HANDLE *h : { &s_process, &s_job, &s_stdin }) {
        if (*h)
            CloseHandle(*h);
        *h = nullptr;
    }
}
