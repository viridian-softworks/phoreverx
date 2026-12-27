/* The setup's work is done by a Python script with the tools in toolchain\,
 * both beside this program. This starts it and reads the lines it prints. */
#include "setup_run.h"

#include <shellapi.h>
#include <shobjidl.h>

static SetupStatus s_status;
static HANDLE s_job, s_process, s_pipe;
static std::string s_line;

/* A file beside this program. */
static std::wstring beside(const wchar_t *name)
{
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring path = exe;
    path.resize(path.find_last_of(L'\\') + 1);
    return path + name;
}

static void fail(const char *why)
{
    s_status.state = SETUP_FAILED;
    s_status.text = why;
}

std::wstring setup_ask_iso(HWND owner)
{
    static const COMDLG_FILTERSPEC types[] = { { L"Xbox disc images", L"*.iso;*.xiso" }, { L"All files", L"*.*" } };
    std::wstring path;
    IFileOpenDialog *dialog = nullptr;
    IShellItem *item = nullptr;
    PWSTR name = nullptr;

    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        dialog->SetTitle(L"Choose your disc image");
        dialog->SetFileTypes(2, types);
        if (SUCCEEDED(dialog->Show(owner)) && SUCCEEDED(dialog->GetResult(&item))) {
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &name))) {
                path = name;
                CoTaskMemFree(name);
            }
            item->Release();
        }
        dialog->Release();
    }
    if (SUCCEEDED(com))
        CoUninitialize();
    return path;
}

static void close_run()
{
    for (HANDLE *h : { &s_pipe, &s_process, &s_job }) {     /* the job ends what still runs */
        if (*h)
            CloseHandle(*h);
        *h = nullptr;
    }
    s_line.clear();
}

void setup_start(const wchar_t *iso)
{
    SECURITY_ATTRIBUTES inherit = { sizeof inherit, nullptr, TRUE };
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
    STARTUPINFOEXW si = {};
    PROCESS_INFORMATION pi = {};
    HANDLE out = nullptr;
    const std::wstring python = beside(L"toolchain\\python\\python.exe"), root = beside(L"");
    std::wstring command = L"\"" + python + L"\" tools\\setup_game.py \"" + iso + L"\"";

    close_run();
    s_status = SetupStatus();
    if (GetFileAttributesW(python.c_str()) == INVALID_FILE_ATTRIBUTES)
        return fail("Part of the setup is missing. Unpack the whole download, then start the setup from there.");

    /* In a job, so that cancelling, or closing this window, also ends the
     * compilers it has started. */
    s_job = CreateJobObjectW(nullptr, nullptr);
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(s_job, JobObjectExtendedLimitInformation, &limits, sizeof limits);

    /* Only the pipe is inherited, and the process is born in the job. */
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 2, 0, &size);
    std::string list(size, '\0');
    si.StartupInfo.cb = sizeof si;
    si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)&list[0];
    bool ok = s_job && CreatePipe(&s_pipe, &out, &inherit, 1 << 16)
        && SetHandleInformation(s_pipe, HANDLE_FLAG_INHERIT, 0)
        && InitializeProcThreadAttributeList(si.lpAttributeList, 2, 0, &size);
    if (ok) {
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = out;
        /* Below normal, which the compilers inherit: they use every core, and
         * the PC should stay usable. */
        ok = UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
                                       &s_job, sizeof s_job, nullptr, nullptr)
            && UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                         &out, sizeof out, nullptr, nullptr)
            && CreateProcessW(python.c_str(), &command[0], nullptr, nullptr, TRUE,
                              CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | EXTENDED_STARTUPINFO_PRESENT,
                              nullptr, root.c_str(), &si.StartupInfo, &pi);
        DeleteProcThreadAttributeList(si.lpAttributeList);
    }
    if (out)
        CloseHandle(out);
    if (!ok) {
        close_run();
        return fail("Could not start the setup's tools. A virus scanner may have blocked them.");
    }
    CloseHandle(pi.hThread);
    s_process = pi.hProcess;
    s_status.state = SETUP_WORKING;
    s_status.text = "Starting";
}

void setup_cancel()
{
    close_run();
    s_status = SetupStatus();
}

static void read_line(const std::string &line)
{
    if (!line.compare(0, 10, "@progress ")) {
        const size_t space = line.find(' ', 10);
        s_status.percent = atoi(line.c_str() + 10);
        if (space != std::string::npos)
            s_status.text = line.substr(space + 1);
    } else if (!line.compare(0, 7, "@error ")) {
        fail(line.c_str() + 7);
    } else if (line == "@done") {
        s_status.state = SETUP_DONE;
        s_status.percent = 100;
    }
}

const SetupStatus &setup_poll()
{
    if (s_status.state != SETUP_WORKING)
        return s_status;
    /* Asked before reading, so that nothing it printed last is missed. */
    const bool ended = WaitForSingleObject(s_process, 0) == WAIT_OBJECT_0;
    char text[4096];
    DWORD n = 0;
    while (PeekNamedPipe(s_pipe, nullptr, 0, nullptr, &n, nullptr) && n
           && ReadFile(s_pipe, text, sizeof text, &n, nullptr) && n)
        for (DWORD i = 0; i < n; i++) {
            if (text[i] == '\n') {
                read_line(s_line);
                s_line.clear();
            } else if (text[i] != '\r') {
                s_line += text[i];
            }
        }
    if (ended && s_status.state == SETUP_WORKING)
        fail("The setup stopped unexpectedly.");
    if (s_status.state != SETUP_WORKING)
        close_run();
    return s_status;
}

bool setup_play()
{
    STARTUPINFOW si = {};
    PROCESS_INFORMATION pi = {};
    const std::wstring game = beside(L"PhoreverX.exe"), root = beside(L"");

    si.cb = sizeof si;
    if (!CreateProcessW(game.c_str(), nullptr, nullptr, nullptr, FALSE, 0, nullptr, root.c_str(), &si, &pi))
        return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

void setup_open_log()
{
    ShellExecuteW(nullptr, L"open", beside(L"logs\\setup.log").c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}
